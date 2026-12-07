// This file is a part of Julia. License is MIT: https://julialang.org/license

// Runs a WASI preview1 module (wasm32 or wasm64) under Node with JSPI:
//
//   node run.mjs [--module-name=NAME] [--trace] module.wasm [args...]
//
// The module sees the host's standard streams as descriptors 0-2, the root
// directory preopened as "/" (descriptor 3), and the host's environment
// with PWD set to the host's working directory. Its libuv imports come from
// the import module NAME (default "julia_host"). --trace logs each call of
// that module to standard error.
//
// Exit status: the module's, or 1 when the host detects a failure (a trap,
// or a wait that nothing can end).

import { readFileSync, realpathSync } from 'node:fs';
import { pathToFileURL } from 'node:url';
import process from 'node:process';

import { Kernel, Memory, ExitStatus } from './kernel.mjs';
import { wasi } from './wasi.mjs';
import { uvHost } from './uv.mjs';
import { nodeSystem } from './node.mjs';

// Whether the module's memory (defined or imported) is a memory64.
export function memoryIs64(bytes) {
  let p = 8;
  const u8 = () => bytes[p++];
  const leb = () => { let r = 0, s = 0, b; do { b = bytes[p++]; r += (b & 0x7f) * 2 ** s; s += 7; } while (b & 0x80); return r; };
  const name = () => { const n = leb(); p += n; };
  const limits = () => { const f = leb(); leb(); if (f & 1) leb(); return f; };
  while (p < bytes.length) {
    const id = u8(), size = leb(), end = p + size;
    if (id === 2) {
      for (let n = leb(); n > 0; n--) {
        name(); name();
        const kind = u8();
        if (kind === 0) leb();
        else if (kind === 1) { u8(); limits(); }
        else if (kind === 2) return (limits() & 4) !== 0;
        else if (kind === 3) { u8(); u8(); }
        else if (kind === 4) { u8(); leb(); }
      }
    } else if (id === 5) {
      return leb() > 0 && (limits() & 4) !== 0;
    }
    p = end;
  }
  return false;
}

// Instantiates `bytes` and returns {instance, kernel, sys}. `extra` adds
// import modules (for example the runtime's task switch).
export function instantiate(bytes, { args, env, moduleName = 'julia_host', extra = {}, trace = false }) {
  const is64 = memoryIs64(bytes);
  const module = new WebAssembly.Module(bytes);
  let instance;
  const mem = new Memory(is64, () => instance.exports.memory);
  const kernel = new Kernel();
  const sys = nodeSystem();
  for (let fd = 0; fd < 3; fd++) kernel.set(fd, sys.stdio(kernel, fd));
  kernel.set(3, sys.preopen(kernel, '/'));
  const host = uvHost({ mem, kernel, sys, is64 });
  if (trace) traceHost(host);
  const imports = {
    wasi_snapshot_preview1: wasi({ mem, kernel, sys, args, env })(module),
    [moduleName]: { ...host, ...(extra[moduleName] ?? {}) },
  };
  for (const [name, value] of Object.entries(extra)) if (name !== moduleName) imports[name] = value;
  instance = new WebAssembly.Instance(module, imports);
  return { instance, kernel, sys, is64 };
}

function traceHost(host) {
  const log = (s) => process.stderr.write(`[host] ${s}\n`);
  const io = host.io;
  host.io = (op, req, reqLen, res, resCap, token) => {
    const r = io(op, req, reqLen, res, resCap, token);
    log(`io op=${op} token=${BigInt.asUintN(64, token)} -> ${r}`);
    return r;
  };
  const wake = host.wake;
  host.wake = () => { log('wake'); wake(); };
}

async function main(argv) {
  let moduleName = 'julia_host';
  let trace = false;
  while (argv.length > 0 && argv[0].startsWith('--')) {
    const a = argv.shift();
    if (a.startsWith('--module-name=')) moduleName = a.slice('--module-name='.length);
    else if (a === '--trace') trace = true;
    else { process.stderr.write(`host: unknown option ${a}\n`); return 2; }
  }
  const file = argv[0];
  if (!file) { process.stderr.write('usage: run.mjs [--module-name=NAME] [--trace] module.wasm [args...]\n'); return 2; }
  const env = { ...process.env, PWD: process.cwd() };
  const { instance, sys } = instantiate(readFileSync(file), { args: [file, ...argv.slice(1)], env, moduleName, trace });

  let done;
  const finished = new Promise((resolve) => { done = resolve; });
  const start = WebAssembly.promising(instance.exports._start);
  start().then(() => done(0), (error) => {
    if (error instanceof ExitStatus) return done(error.code);
    process.stderr.write(`host: ${error?.stack ?? error}\n`);
    done(1);
  });
  // The host's event loop emptied while the module still waits: nothing
  // can end that wait.
  const deadlock = () => { process.stderr.write('host: deadlock, the module waits for an event that cannot come\n'); done(1); };
  process.once('beforeExit', deadlock);
  const code = await finished;
  process.off('beforeExit', deadlock);
  sys.resetTerminal();
  return code;
}

if (process.argv[1] && pathToFileURL(realpathSync(process.argv[1])).href === import.meta.url)
  process.exit(await main(process.argv.slice(2)));
