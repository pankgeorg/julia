// This file is a part of Julia. License is MIT: https://julialang.org/license

// Runs a WASI preview1 module (wasm32 or wasm64) with JSPI on the web
// platform, in a page or a dedicated worker, with the services of web.mjs:
// the counterpart of run.mjs, which is the Node command line.
//
//   const image = await loadImage(url);
//   const run = await start({ ...image, sys, args, env });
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
// The engine's stack size cannot be read on the web: unless the embedder
// gives a bound, the loader measures the stack of an execution entered
// through WebAssembly.promising, as every execution of the module is, and
// passes it to the export engine_stack (engine-stack.mjs, src/wasm-host.h).
// It does not start a module it has no usable value for.
//
// Status: the module's, 130 as above, or 1 when the host detects a failure
// (a trap, or the engine's stack exhausted, after which the module is not
// entered again). Unlike Node, a page has no "nothing left to do" moment, so
// a wait that nothing can end is not detected.

import { ExitStatus } from './kernel.mjs';
import { juliaHost, isStackExhaustion } from './julia.mjs';
import { memoryIs64, link, deliverInterrupts } from './instance.mjs';
import { imageMarker } from './image-data.mjs';
import { compileImage, fetchImageManifest } from './image-data-web.mjs';
import { MemFS, addTar } from './memfs.mjs';
import { webSystem } from './web.mjs';
import { measureEngineStack } from './engine-stack.mjs';

// The engine_stack values the runtime uses; it ignores others (src/wasm-host.h).
export const ENGINE_STACK_MIN = 64 * 1024;
export const ENGINE_STACK_MAX = 2 ** 30;

// The value to pass to `module`'s engine_stack export, or null if it has
// none: `given`, a bound the embedder supplies, as is; otherwise the measured
// stack of a JSPI execution. Returns {bytes, measured, ms} (`measured`: null
// when given). Throws when neither gives a value the runtime uses, rather
// than let it assume a size.
export async function engineStackHint(module, given = null) {
  if (!WebAssembly.Module.exports(module).some((e) => e.name === 'engine_stack')) return null;
  const usable = (b) => Number.isInteger(b) && b >= ENGINE_STACK_MIN && b <= ENGINE_STACK_MAX;
  if (given !== null) {
    if (!usable(given)) throw new RangeError(`engineStack ${given}: the runtime uses ${ENGINE_STACK_MIN} to ${ENGINE_STACK_MAX} bytes`);
    return { bytes: given, measured: null, ms: 0 };
  }
  const m = await measureEngineStack({ kinds: ['jspi'] });
  if (m.jspi === undefined)
    throw new Error(`cannot measure the engine's stack (${m.errors.jspi}): give engineStack, a bound in bytes of the stack of an execution entered through WebAssembly.promising`);
  const bytes = Math.min(ENGINE_STACK_MAX, m.jspi);
  if (!usable(bytes))
    throw new Error(`the measured engine stack, ${m.jspi} bytes, is below what the runtime uses: give engineStack`);
  return { bytes, measured: m.jspi, ms: Math.round(m.ms) };
}

export { INTERRUPT_GRACE } from './instance.mjs';

// An error's message and where it was thrown; not every engine's `stack`
// includes the message.
export const errorText = (e) => {
  const text = `${e}`;
  const stack = e?.stack;
  if (typeof stack !== 'string' || stack === '') return text;
  return stack.includes(text) ? stack : `${text}\n${stack}`;
};

// Reads the start of the module at `url` until its memory type is known.
export async function urlIs64(url, signal) {
  const response = await fetch(url, { signal });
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

const splitImages = new WeakMap();

export async function loadImage(url, { verify = true, signal } = {}) {
  const moduleURL = new URL(url, globalThis.location?.href);
  const abort = new AbortController();
  const loading = signal ? AbortSignal.any([signal, abort.signal]) : abort.signal;
  const manifest = fetchImageManifest(moduleURL, loading);
  manifest.catch(() => {});
  let imageData;
  try {
    const [image, is64] = await Promise.all([
      compileImage(fetch(moduleURL, { signal: loading }), moduleURL, manifest, verify, loading),
      urlIs64(moduleURL, loading),
    ]);
    ({ imageData } = image);
    if (imageData) splitImages.set(image.module, imageData);
    return { module: image.module, is64 };
  } finally {
    if (!imageData) abort.abort();
  }
}

// Instantiates `module` (a WebAssembly.Module whose memory is 64-bit if
// `is64`) with the services `sys` (web.mjs) and starts its _start.
// `installCode` enables synchronous installation of guest-compiled code (default true).
// `preopens`: [{host, guest}], MemFS directories. `engineStack`: the value
// for the module's engine_stack export, measured if not given
// (engineStackHint). Returns {instance, kernel, host, julia, done,
// stop(code), engineStack (engineStackHint's result)}; `done` resolves to the
// exit status once the module has ended and its output was handed on.
export async function start({ module, is64, sys, args, env, preopens = [{ host: '/', guest: '/' }],
  moduleName = null, processes = true, installCode = true, engineStack = null }) {
  let finished = false;
  let done;
  const result = new Promise((resolve) => { done = resolve; });
  let stopInterrupts = () => {};
  let linked = null;
  const finish = (code) => {
    if (finished) return;
    finished = true;
    julia.dispose();
    linked.kernel.stop();
    stopInterrupts();
    sys.drainOutput().then(() => { linked.dispose(); done(code); });
  };
  const failed = (error) => {
    if (error instanceof ExitStatus) return finish(error.code);
    const text = isStackExhaustion(error)
      ? `host: the engine's stack was exhausted (${error.message}), which the runtime cannot recover from; exiting\n`
      : `host: ${error?.stack ?? error}\n`;
    try { linked.kernel.get(2)?.write(new TextEncoder().encode(text), true); } catch {}
    finish(1);
  };
  const julia = juliaHost({ fail: failed });
  let instance;
  let imageData;
  try {
    linked = link(module, { is64, sys, args, env, moduleName, preopens, processes, installCode,
      hostExtra: julia.imports });
    const image = splitImages.get(module);
    if (!image && imageMarker(module) !== null) throw new Error('compiled split image must come from loadImage()');
    imageData = image?.forInstance();
    engineStack = await engineStackHint(module, engineStack);
    instance = await WebAssembly.instantiate(module, linked.imports);
    await imageData?.initialize(instance);
    linked.attach(instance);
    if (typeof instance.exports._start !== 'function') throw new Error('the module exports no _start function');
    julia.attach(instance, module, linked.moduleName);
    if (engineStack !== null) instance.exports.engine_stack(is64 ? BigInt(engineStack.bytes) : engineStack.bytes);
  } catch (e) {
    julia.dispose();
    linked?.dispose();
    throw e;
  } finally {
    imageData?.cancel();
  }
  const { kernel, host } = linked;
  kernel.onTerminate = (signum) => finish(128 + signum);
  stopInterrupts = deliverInterrupts({ instance, kernel, sys, host }, (code) => finish(code));
  const instantiated = performance.now();
  const run = WebAssembly.promising(instance.exports._start);
  run().then(() => finish(0), failed);
  return { instance, kernel, host, julia, done: result, stop: finish, instantiated, engineStack };
}

// Everything from a description to a running module, in the realm that
// calls it. `config`: {module (URL), args, env, bundles: [{url, at}] (tar
// archives added to the MemFS below `at`), dirs (directories to create),
// files: [{path, text} or {path, url}], terminal ({cols, rows} or null),
// pid, engineStack (bytes; measured if absent), installCode (default true),
// downloadProxy (optional map of upstream origins to same-origin prefixes),
// verifyImage (default true)}. `out(fd, u8)` receives
// output (u8 is only valid during the call). Returns {run, sys, fs, times,
// bundleBytes, engineStack} once the module has started; times are
// milliseconds from the call (`instantiated`: when _start was called).
export async function boot(config, out) {
  const t0 = performance.now();
  const times = {};
  const mark = (what) => { times[what] = Math.round(performance.now() - t0); };
  const fs = new MemFS({ uid: 0, gid: 0 });
  const abort = new AbortController();
  try {
    const loaded = loadImage(config.module, { verify: config.verifyImage, signal: abort.signal });
    loaded.catch(() => {});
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
    const image = await loaded;
    mark('compiled');
    const sys = webSystem({
      fs, terminal: config.terminal ?? null, pid: config.pid ?? 1, downloadProxy: config.downloadProxy,
      stdout: (u8) => out(1, u8), stderr: (u8) => out(2, u8),
    });
    const run = await start({ ...image, sys, args: config.args, env: config.env ?? {},
      installCode: config.installCode, engineStack: config.engineStack ?? null });
    times.instantiated = Math.round(run.instantiated - t0);
    const split = splitImages.get(image.module);
    if (split) times[`placed ${split.count} image data chunks`] = times.instantiated;
    mark('first suspension');
    return { run, sys, fs, times, bundleBytes, engineStack: run.engineStack };
  } finally {
    abort.abort();
  }
}
