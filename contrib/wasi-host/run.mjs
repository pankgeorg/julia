// This file is a part of Julia. License is MIT: https://julialang.org/license

// Runs a WASI preview1 module (wasm32 or wasm64) under Node with JSPI:
//
//   node run.mjs [options] module.wasm [args...]
//
//   --dir=HOST[::GUEST]  preopen host directory HOST as GUEST (default: the
//                        same name); repeatable. Without it, "/" is preopened.
//   --allow-processes    let the module start host processes and signal
//                        processes it did not start
//   --host-env           give the module the host's environment
//   --env=NAME[=VALUE]   give the module NAME, with VALUE or the host's
//                        value; repeatable
//   --argv0=NAME         the module's argv[0] (default: module.wasm)
//   --module-name=NAME   check the name of the module's host import module
//   --trace              log each call of that module to standard error
//
// Two configurations. Without --dir the module is trusted: it sees the
// whole host file system as "/", the host's environment, and may start and
// signal processes, as the user running the host. With --dir it sees only
// the preopened directories; it may not start processes or signal any but
// its own children, and gets no host environment, unless --allow-processes
// and --host-env say otherwise. A child runs natively with the authority of
// the user running the host: its file, arguments and environment are not
// confined. Either way PWD is the host's working directory as the module
// names it (unset if no preopen contains it), and a child gets the module's
// environment and working directory unless the module gives others. Its
// libuv imports come from the one import module, other than WASI's, that
// imports wait, wake or io.
//
// Interrupts: SIGINT, or the terminal's interrupt character in raw mode
// when the module is not reading standard input (the character is then
// not input), is an interrupt. It is delivered (the `interrupt` export is
// called, then the module woken) while the module is suspended in the host,
// and otherwise at its next wait, of any deadline; a preview1 read or poll
// that is waiting, or starts with one pending, ends with EINTR. A second
// interrupt within INTERRUPT_GRACE ms ends the run at once with status 130.
// The host's JavaScript cannot run while the module computes: a SIGINT
// then waits for the module's next wait if the module has ever yielded
// (waited with deadline 0), and otherwise has its default action
// (termination), so that a module that never waits can still be stopped.
//
// Exit status: the module's, 130 as above, or 1 when the host detects a
// failure (a trap, or a wait that nothing can end). When the module ends,
// the host closes everything it had open and kills the children it did not
// start detached, then ends when Node has nothing left to do (or after
// EXIT_GRACE ms, saying what was left).

import { readFileSync, realpathSync } from 'node:fs';
import { pathToFileURL } from 'node:url';
import process from 'node:process';

import { Kernel, Memory, ExitStatus } from './kernel.mjs';
import { wasi } from './wasi.mjs';
import { uvHost } from './uv.mjs';
import { nodeSystem } from './node.mjs';
import { juliaHost, isStackExhaustion } from './julia.mjs';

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

// The module's name for the host path `path` through `preopens`
// ([{host, guest}]), or null.
export function guestPath(preopens, path) {
  for (const { host, guest } of preopens) {
    if (host === '/') return guest === '/' ? path : path === '/' ? guest : guest + path;
    if (path === host) return guest;
    if (path.startsWith(`${host}/`)) return (guest === '/' ? '' : guest) + path.slice(host.length);
  }
  return null;
}

// Instantiates `bytes` and returns {instance, module, kernel, sys, is64,
// moduleName, host, dispose}. `preopens` ([{host, guest}]) are opened in
// order from descriptor 3. `processes`: whether the module may start
// processes and signal those it did not start. `hostExtra` adds functions
// to the host import module (for example the runtime's task switch);
// `extra` adds other import modules. dispose() releases everything the
// instance holds at the host (see the header for children); if
// instantiation fails, what it had opened is released before it throws.
export function instantiate(bytes, { args, env, moduleName = null, hostExtra = {}, extra = {}, trace = false,
  preopens = [{ host: '/', guest: '/' }], processes = true }) {
  const is64 = memoryIs64(bytes);
  const module = new WebAssembly.Module(bytes);
  const name = hostModuleName(module, moduleName);
  let instance;
  const mem = new Memory(is64, () => instance.exports.memory);
  const kernel = new Kernel();
  const sys = nodeSystem();
  let uv = null;
  const dispose = () => {
    kernel.closeAll();
    uv?.dispose();
    sys.dispose();
  };
  try {
    for (let fd = 0; fd < 3; fd++) kernel.set(fd, sys.stdio(kernel, fd));
    for (const { host: dir, guest } of preopens) kernel.preopen(guest, sys.preopen(kernel, dir));
    uv = uvHost({ mem, kernel, sys, is64, processes, env, cwd: env.PWD ?? '/' });
    const host = { ...uv.imports };
    if (trace) traceHost(host);
    const stackPointer = () => instance?.exports.__stack_pointer ?? null;
    const imports = { ...extra, [PREVIEW1]: wasi({ mem, kernel, sys, args, env, stackPointer })(module) };
    if (name !== null) {
      const provided = { ...host, ...hostExtra };
      const missing = WebAssembly.Module.imports(module)
        .filter((i) => i.module === name && !(i.name in provided)).map((i) => i.name);
      if (missing.length > 0) throw new Error(`the host does not provide ${name}.${missing.join(`, ${name}.`)}`);
      imports[name] = provided;
    }
    instance = new WebAssembly.Instance(module, imports);
  } catch (e) {
    dispose();
    throw e;
  }
  return { instance, module, kernel, sys, is64, moduleName: name, host: uv, dispose };
}

// Delivers interrupts to `instance` as the header describes; `fail(code)`
// ends the run. Returns a function that stops delivering them.
export function deliverInterrupts({ instance, kernel, sys, host }, fail, grace = INTERRUPT_GRACE) {
  const interrupt = instance.exports.interrupt;
  if (typeof interrupt !== 'function') return () => {};
  let last = -Infinity;
  kernel.onInterrupt = () => {
    try { interrupt(); } catch {}
    host.imports.wake();
  };
  const request = () => {
    const now = sys.now();
    if (now - last < grace) { fail(130); return; }
    last = now;
    kernel.interrupt();
  };
  const source = sys.interruptSource(request);
  // The terminal is read through any descriptor that refers to it (the
  // module may read a duplicate of descriptor 0).
  const terminal = kernel.get(0);
  const readsTerminal = () => {
    for (const fd of kernel.reading.keys()) if (kernel.get(fd) === terminal) return true;
    for (const fd of host.watchedForReading()) if (kernel.get(fd) === terminal) return true;
    return false;
  };
  sys.onInterruptChar = () => {
    if (readsTerminal()) return false;
    request();
    return true;
  };
  kernel.onIdle = (waiting) => (waiting || kernel.yields > 0 ? source.arm() : source.disarm());
  return () => { kernel.onIdle = null; kernel.onInterrupt = null; source.disarm(); sys.onInterruptChar = null; };
}
export const INTERRUPT_GRACE = 1000;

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

const USAGE = 'usage: run.mjs [--dir=HOST[::GUEST]]... [--allow-processes] [--host-env] [--env=NAME[=VALUE]]...\n'
  + '              [--argv0=NAME] [--module-name=NAME] [--trace] [--] module.wasm [args...]\n';

// Set when the run ends by a second interrupt: exit without waiting.
let quit = false;

async function main(argv) {
  let moduleName = null;
  let trace = false;
  let argv0 = null;
  let allowProcesses = false, hostEnv = false;
  const preopens = [];
  const vars = [];
  while (argv.length > 0 && argv[0].startsWith('--')) {
    const a = argv.shift();
    if (a === '--') break;
    if (a === '--allow-processes') allowProcesses = true;
    else if (a === '--host-env') hostEnv = true;
    else if (a.startsWith('--env=')) vars.push(a.slice('--env='.length));
    else if (a.startsWith('--module-name=')) moduleName = a.slice('--module-name='.length);
    else if (a.startsWith('--argv0=')) argv0 = a.slice('--argv0='.length);
    else if (a.startsWith('--dir=')) {
      const [dir, guest] = a.slice('--dir='.length).split('::');
      let host;
      try { host = realpathSync(dir); } catch (e) { process.stderr.write(`host: ${dir}: ${e.message}\n`); return 2; }
      preopens.push({ host, guest: guest ?? dir });
    } else if (a === '--trace') trace = true;
    else { process.stderr.write(`host: unknown option ${a}\n`); return 2; }
  }
  const file = argv[0];
  if (!file) { process.stderr.write(USAGE); return 2; }
  const trusted = preopens.length === 0;
  if (trusted) preopens.push({ host: '/', guest: '/' });
  if (preopens.some((p) => !p.guest.startsWith('/'))) { process.stderr.write('host: a preopen must be named by an absolute path\n'); return 2; }
  const env = trusted || hostEnv ? { ...process.env } : {};
  for (const v of vars) {
    const i = v.indexOf('=');
    if (i > 0) env[v.slice(0, i)] = v.slice(i + 1);
    else if (process.env[v] !== undefined) env[v] = process.env[v];
  }
  delete env.PWD;
  const pwd = guestPath(preopens, realpathSync(process.cwd()));
  if (pwd !== null) env.PWD = pwd;
  let done;
  const finished = new Promise((resolve) => { done = resolve; });
  let inst;
  // The run ends: nothing the module waits for resumes it any more, while
  // what it wrote can still drain.
  const finish = (code) => {
    julia.dispose();
    inst?.kernel.stop();
    done(code);
  };
  const failed = (error) => {
    if (error instanceof ExitStatus) return finish(error.code);
    if (isStackExhaustion(error))
      process.stderr.write(`host: the engine's stack was exhausted (${error.message}), which the runtime cannot recover from; exiting\n`);
    else
      process.stderr.write(`host: ${error?.stack ?? error}\n`);
    finish(1);
  };
  const julia = juliaHost({ fail: failed });
  try {
    inst = instantiate(readFileSync(file), {
      args: [argv0 ?? file, ...argv.slice(1)], env, moduleName, trace, preopens,
      processes: trusted || allowProcesses, hostExtra: julia.imports,
    });
  } catch (e) {
    process.stderr.write(`host: ${e.message}\n`);
    return 1;
  }
  const { instance, sys } = inst;
  // A hint of the engine's stack size per execution (src/wasm-host.h): V8's
  // main stack is --stack-size and each JSPI stack
  // --wasm-stack-switching-stack-size, both in KiB, 984 unless given as
  // --flag=value to node itself.
  if (typeof instance.exports.engine_stack === 'function') {
    const kib = (flag) => {
      const a = process.execArgv.findLast((x) => x.startsWith(`--${flag}=`));
      return a === undefined ? 984 : Number(a.slice(flag.length + 3));
    };
    const bytes = Math.min(kib('stack-size'), kib('wasm-stack-switching-stack-size')) * 1024;
    instance.exports.engine_stack(inst.is64 ? BigInt(bytes) : bytes);
  }
  if (typeof instance.exports._start !== 'function') {
    process.stderr.write('host: the module exports no _start function\n');
    inst.dispose();
    return 1;
  }
  try {
    julia.attach(instance, inst.module, inst.moduleName);
  } catch (e) {
    process.stderr.write(`host: ${e.message}\n`);
    inst.dispose();
    return 1;
  }

  // A second interrupt stops the module at once: nothing it waits for
  // resumes it, and its output is not waited for.
  const stopInterrupts = deliverInterrupts(inst, (code) => {
    process.stderr.write('host: interrupted\n');
    quit = true;
    stopInterrupts?.();
    julia.dispose();
    inst.dispose();
    done(code);
  });
  const start = WebAssembly.promising(instance.exports._start);
  start().then(() => finish(0), failed);
  // The host's event loop emptied while the module still waits: nothing
  // can end that wait.
  const deadlock = () => { process.stderr.write('host: deadlock, the module waits for an event that cannot come\n'); finish(1); };
  process.once('beforeExit', deadlock);
  const code = await finished;
  process.off('beforeExit', deadlock);
  stopInterrupts();
  if (!quit) await sys.drainOutput();
  inst.dispose();
  return code;
}

const EXIT_GRACE = 1000;

if (process.argv[1] && pathToFileURL(realpathSync(process.argv[1])).href === import.meta.url) {
  process.exitCode = await main(process.argv.slice(2));
  if (quit) process.exit();
  setTimeout(() => {
    const left = process.getActiveResourcesInfo().filter((r) => r !== 'Timeout');
    if (left.length > 0) process.stderr.write(`host: left at exit: ${left.join(', ')}\n`);
    process.exit();
  }, EXIT_GRACE).unref();
}
