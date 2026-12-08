// This file is a part of Julia. License is MIT: https://julialang.org/license

// Runs a WASI preview1 module (wasm32 or wasm64) with JSPI on the web
// platform, in a page or a dedicated worker, with the services of web.mjs:
// the counterpart of run.mjs, which is the Node command line.
//
//   const module = await compileModule(url);        // streaming, cached
//   const run = await start({ module, is64, sys, args, env });
//   const status = await run.done;
//
// The module's preopens name MemFS directories; by default "/" is the whole
// MemFS. Interrupts (sys.interrupt(), or the terminal's interrupt character
// in raw mode when the module is not reading standard input) are delivered
// as run.mjs delivers them: while the module is suspended in the host, else
// at its next wait; a second one within INTERRUPT_GRACE ms ends the run with
// status 130. The host's JavaScript cannot run while the module computes
// without waiting: only the embedder can stop such a module, by ending the
// worker it runs in (a page has no such escape).
//
// The engine's stack size cannot be read on the web: the loader measures the
// stack of an execution entered through WebAssembly.promising, as every
// execution of the module is, and passes ENGINE_STACK_SHARE of it to the
// export engine_stack (engine-stack.mjs, src/wasm-host.h).
//
// Status: the module's, 130 as above, or 1 when the host detects a failure
// (a trap, or the engine's stack exhausted, after which the module is not
// entered again). Unlike Node, a page has no "nothing left to do" moment, so
// a wait that nothing can end is not detected.

import { Kernel, Memory, ExitStatus } from './kernel.mjs';
import { wasi } from './wasi.mjs';
import { uvHost } from './uv.mjs';
import { juliaHost, isStackExhaustion } from './julia.mjs';
import { MemFS, addTar } from './memfs.mjs';
import { webSystem } from './web.mjs';
import { measureEngineStack } from './engine-stack.mjs';

// The runtime bounds a task's engine stack use by its linear stack, allowing
// a compiled frame 4/3 of its linear frame in engine stack. SpiderMonkey's
// frames for that code take up to 1.47 times their linear frame, so the
// loader declares 7/8 of the measured stack: enough for frames up to 1.52
// times their linear frame.
export const ENGINE_STACK_SHARE = 7 / 8;

const PREVIEW1 = 'wasi_snapshot_preview1';
const HOST_NAMES = new Set(['wait', 'wake', 'io']);
export const INTERRUPT_GRACE = 1000;

// Whether the memory described by the module bytes `bytes` (or a prefix of
// them) is a memory64: true or false, or null if the prefix ends before
// the memory's type and the code section.
export function memoryIs64(bytes) {
  let p = 8;
  const more = () => { if (p >= bytes.length) throw RangeError('short'); return bytes[p++]; };
  const leb = () => { let r = 0, s = 0, b; do { b = more(); r += (b & 0x7f) * 2 ** s; s += 7; } while (b & 0x80); return r; };
  const name = () => { const n = leb(); p += n; };
  const limits = () => { const f = leb(); leb(); if (f & 1) leb(); return f; };
  try {
    while (p < bytes.length) {
      const id = more(), size = leb(), end = p + size;
      if (id === 2) {
        for (let n = leb(); n > 0; n--) {
          name(); name();
          const kind = more();
          if (kind === 0) leb();
          else if (kind === 1) { more(); limits(); }
          else if (kind === 2) return (limits() & 4) !== 0;
          else if (kind === 3) { more(); more(); }
          else if (kind === 4) { more(); leb(); }
        }
      } else if (id === 5) {
        return leb() > 0 && (limits() & 4) !== 0;
      } else if (id === 10 || id === 11) return false;
      p = end;
    }
    return null;
  } catch (e) {
    if (e instanceof RangeError) return null;
    throw e;
  }
}

// Reads the start of the module at `url` until its memory type is known.
export async function urlIs64(url) {
  const response = await fetch(url);
  if (!response.ok) throw new Error(`${url}: ${response.status}`);
  const reader = response.body.getReader();
  let bytes = new Uint8Array(0);
  for (;;) {
    const { value, done } = await reader.read();
    if (value) {
      const b = new Uint8Array(bytes.length + value.length);
      b.set(bytes);
      b.set(value, bytes.length);
      bytes = b;
    }
    const r = memoryIs64(bytes);
    if (r !== null || done) {
      reader.cancel().catch(() => {});
      return r === true;
    }
  }
}

// Compiles the module at `url` while it downloads (the browser may cache
// the compiled code with the response).
export function compileModule(url) {
  return WebAssembly.compileStreaming(fetch(url));
}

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

// Instantiates `module` (a WebAssembly.Module whose memory is 64-bit if
// `is64`) with the services `sys` (web.mjs) and starts its _start.
// `preopens`: [{host, guest}], MemFS directories. `engineStack`: the bytes
// of engine stack each execution has, measured here if not given. Returns
// {instance, kernel, host, julia, done, stop(code), engineStack}; `done`
// resolves to the exit status once the module has ended and its output was
// handed on.
export async function start({ module, is64, sys, args, env, preopens = [{ host: '/', guest: '/' }],
  moduleName = null, processes = true, engineStack = null }) {
  const name = hostModuleName(module, moduleName);
  let instance;
  const mem = new Memory(is64, () => instance.exports.memory);
  const kernel = new Kernel();
  let uv = null;
  let finished = false;
  let done;
  const result = new Promise((resolve) => { done = resolve; });
  const dispose = () => {
    kernel.closeAll();
    uv?.dispose();
    sys.dispose();
  };
  const finish = (code) => {
    if (finished) return;
    finished = true;
    julia.dispose();
    kernel.stop();
    stopInterrupts();
    sys.drainOutput().then(() => { dispose(); done(code); });
  };
  const failed = (error) => {
    if (error instanceof ExitStatus) return finish(error.code);
    const text = isStackExhaustion(error)
      ? `host: the engine's stack was exhausted (${error.message}), which the runtime cannot recover from; exiting\n`
      : `host: ${error?.stack ?? error}\n`;
    try { kernel.get(2)?.write(new TextEncoder().encode(text), true); } catch {}
    finish(1);
  };
  const julia = juliaHost({ fail: failed });
  let stopInterrupts = () => {};
  try {
    for (let fd = 0; fd < 3; fd++) kernel.set(fd, sys.stdio(kernel, fd));
    for (const { host: dir, guest } of preopens) kernel.preopen(guest, sys.preopen(kernel, dir));
    uv = uvHost({ mem, kernel, sys, is64, processes, env, cwd: env.PWD ?? '/' });
    const stackPointer = () => instance?.exports.__stack_pointer ?? null;
    const imports = { [PREVIEW1]: wasi({ mem, kernel, sys, args, env, stackPointer })(module) };
    if (name !== null) {
      const provided = { ...uv.imports, ...julia.imports };
      const missing = WebAssembly.Module.imports(module)
        .filter((i) => i.module === name && !(i.name in provided)).map((i) => i.name);
      if (missing.length > 0) throw new Error(`the host does not provide ${name}.${missing.join(`, ${name}.`)}`);
      imports[name] = provided;
    }
    if (engineStack === null && WebAssembly.Module.exports(module).some((e) => e.name === 'engine_stack'))
      engineStack = Math.floor((await measureEngineStack()).jspi * ENGINE_STACK_SHARE);
    instance = await WebAssembly.instantiate(module, imports);
    if (typeof instance.exports._start !== 'function') throw new Error('the module exports no _start function');
    julia.attach(instance, module, name);
    if (engineStack !== null && typeof instance.exports.engine_stack === 'function')
      instance.exports.engine_stack(is64 ? BigInt(engineStack) : engineStack);
  } catch (e) {
    julia.dispose();
    dispose();
    throw e;
  }
  stopInterrupts = deliverInterrupts({ instance, kernel, sys, host: uv }, (code) => finish(code));
  const instantiated = performance.now();
  const run = WebAssembly.promising(instance.exports._start);
  run().then(() => finish(0), failed);
  return { instance, kernel, host: uv, julia, done: result, stop: finish, instantiated, engineStack };
}

// As run.mjs's deliverInterrupts.
function deliverInterrupts({ instance, kernel, sys, host }, fail, grace = INTERRUPT_GRACE) {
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

// Everything from a description to a running module, in the realm that
// calls it. `config`: {module (URL), args, env, bundles: [{url, at}] (tar
// archives added to the MemFS below `at`), dirs (directories to create),
// files: [{path, text} or {path, url}], terminal ({cols, rows} or null),
// pid, engineStack (bytes; measured if absent)}. `out(fd, u8)` receives
// output (u8 is only valid during the call). Returns {run, sys, fs, times,
// bundleBytes, engineStack} once the module has started; times are
// milliseconds from the call (`instantiated`: when _start was called).
export async function boot(config, out) {
  const t0 = performance.now();
  const times = {};
  const mark = (what) => { times[what] = Math.round(performance.now() - t0); };
  const fs = new MemFS({ uid: 0, gid: 0 });
  const compiled = compileModule(config.module);
  const is64 = urlIs64(config.module);
  let bundleBytes = 0;
  await Promise.all((config.bundles ?? []).map(async ({ url, at }) => {
    const r = await fetch(url);
    if (!r.ok) throw new Error(`${url}: ${r.status}`);
    const tar = new Uint8Array(await r.arrayBuffer());
    bundleBytes += tar.length;
    mark(`fetched ${url}`);
    const { files } = addTar(fs, tar, at);
    mark(`unpacked ${files} files from ${url}`);
  }));
  for (const d of config.dirs ?? []) fs.mkdirSync(d, { recursive: true });
  for (const { path, text, url } of config.files ?? []) {
    const bytes = url === undefined ? new TextEncoder().encode(text) : new Uint8Array(await (await fetch(url)).arrayBuffer());
    fs.addFile(path, bytes);
  }
  const sys = webSystem({
    fs, terminal: config.terminal ?? null, pid: config.pid ?? 1,
    stdout: (u8) => out(1, u8), stderr: (u8) => out(2, u8),
  });
  const module = await compiled;
  mark('compiled');
  const run = await start({ module, is64: await is64, sys, args: config.args, env: config.env ?? {},
    engineStack: config.engineStack ?? null });
  times.instantiated = Math.round(run.instantiated - t0);
  mark('first suspension');
  return { run, sys, fs, times, bundleBytes, engineStack: run.engineStack };
}
