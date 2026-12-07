// This file is a part of Julia. License is MIT: https://julialang.org/license

// Runs a WASI preview1 module (wasm32 or wasm64) under Node with JSPI:
//
//   node run.mjs [--module-name=NAME] [--trace] module.wasm [args...]
//
// The module sees the host's standard streams as descriptors 0-2, the root
// directory preopened as "/" (descriptor 3), and the host's environment
// with PWD set to the host's working directory. Its libuv imports come from
// the one import module, other than WASI's, that imports wait, wake or io;
// its name is read from the module (--module-name only checks it).
// --trace logs each call of that module to standard error.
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
import { juliaHost } from './julia.mjs';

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

const PREVIEW1 = 'wasi_snapshot_preview1';
const HOST_NAMES = new Set(['wait', 'wake', 'io']);

// The name of the import module through which `module` reaches the host
// (null if it imports none of the host's functions). Throws if more than
// one module does, or if the module is not `expected` (when given).
export function hostModuleName(module, expected = null) {
  const names = new Set();
  for (const i of WebAssembly.Module.imports(module))
    if (i.module !== PREVIEW1 && HOST_NAMES.has(i.name)) names.add(i.module);
  if (names.size > 1) throw new Error(`host functions are imported from several modules: ${[...names].join(', ')}`);
  const name = names.size === 1 ? [...names][0] : null;
  if (expected !== null && name !== null && name !== expected)
    throw new Error(`the module imports the host as "${name}", not "${expected}"`);
  return name;
}

// Instantiates `bytes` and returns {instance, kernel, sys, is64,
// moduleName}. `hostExtra` adds functions to the host import module (for
// example the runtime's task switch); `extra` adds other import modules.
export function instantiate(bytes, { args, env, moduleName = null, hostExtra = {}, extra = {}, trace = false }) {
  const is64 = memoryIs64(bytes);
  const module = new WebAssembly.Module(bytes);
  const name = hostModuleName(module, moduleName);
  let instance;
  const mem = new Memory(is64, () => instance.exports.memory);
  const kernel = new Kernel();
  const sys = nodeSystem();
  for (let fd = 0; fd < 3; fd++) kernel.set(fd, sys.stdio(kernel, fd));
  kernel.set(3, sys.preopen(kernel, '/'));
  const host = uvHost({ mem, kernel, sys, is64 });
  if (trace) traceHost(host);
  const imports = { ...extra, [PREVIEW1]: wasi({ mem, kernel, sys, args, env })(module) };
  if (name !== null) {
    const provided = { ...host, ...hostExtra };
    const missing = WebAssembly.Module.imports(module)
      .filter((i) => i.module === name && !(i.name in provided)).map((i) => i.name);
    if (missing.length > 0) throw new Error(`the host does not provide ${name}.${missing.join(`, ${name}.`)}`);
    imports[name] = provided;
  }
  instance = new WebAssembly.Instance(module, imports);
  return { instance, kernel, sys, is64, moduleName: name };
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
  let moduleName = null;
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
  let done;
  const finished = new Promise((resolve) => { done = resolve; });
  const failed = (error) => {
    if (error instanceof ExitStatus) return done(error.code);
    process.stderr.write(`host: ${error?.stack ?? error}\n`);
    done(1);
  };
  const julia = juliaHost({ fail: failed });
  let instance, sys;
  try {
    const bytes = readFileSync(file);
    ({ instance, sys } = instantiate(bytes, { args: [file, ...argv.slice(1)], env, moduleName, trace, hostExtra: julia.imports }));
  } catch (e) {
    process.stderr.write(`host: ${e.message}\n`);
    return 1;
  }
  julia.attach(instance);

  const start = WebAssembly.promising(instance.exports._start);
  start().then(() => done(0), failed);
  // The host's event loop emptied while the module still waits: nothing
  // can end that wait.
  const deadlock = () => { process.stderr.write('host: deadlock, the module waits for an event that cannot come\n'); done(1); };
  process.once('beforeExit', deadlock);
  const code = await finished;
  process.off('beforeExit', deadlock);
  julia.detach();
  await sys.drainOutput();
  sys.resetTerminal();
  return code;
}

if (process.argv[1] && pathToFileURL(realpathSync(process.argv[1])).href === import.meta.url)
  process.exit(await main(process.argv.slice(2)));
