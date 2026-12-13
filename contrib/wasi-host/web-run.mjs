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

import { ExitStatus, environmentBytes } from './kernel.mjs';
import { juliaHost, isStackExhaustion } from './julia.mjs';
import { memoryIs64, link, deliverInterrupts } from './instance.mjs';
import { hex, imageMarker } from './image-data.mjs';
import { compileImage, fetchImageManifest } from './image-data-web.mjs';
import { MemFS, addTar } from './memfs.mjs';
import { mountPersistent } from './idbfs.mjs';
import { webSystem } from './web.mjs';
import { measureEngineStack } from './engine-stack.mjs';
import { packageDepot, readPackageBundle } from './pkgimage-web.mjs';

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
export async function urlIs64(url, signal, fetchAsset = globalThis.fetch) {
  const response = await fetchAsset(url, { signal });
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

export async function loadImage(url, { verify = true, signal, fetchAsset = globalThis.fetch, digest, identify = false } = {}) {
  const moduleURL = new URL(url, globalThis.location?.href);
  const abort = new AbortController();
  const loading = signal ? AbortSignal.any([signal, abort.signal]) : abort.signal;
  const manifest = fetchImageManifest(moduleURL, loading, fetchAsset);
  manifest.catch(() => {});
  let imageData;
  try {
    const [image, is64] = await Promise.all([
      compileImage(fetchAsset(moduleURL, { signal: loading }), moduleURL, manifest, verify, loading, fetchAsset, digest, identify),
      urlIs64(moduleURL, loading, fetchAsset),
    ]);
    ({ imageData } = image);
    if (imageData) splitImages.set(image.module, imageData);
    return { module: image.module, is64, bootIdentity: image.bootIdentity, bootIdentityError: image.bootIdentityError };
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
// stop(code), engineStack (engineStackHint's result), failure}; `done`
// resolves to the exit status once the module has ended and its output was
// handed on. `failure` is null unless the host ended the run because of an
// error (a trap, the engine's stack exhausted), which it then holds: status 1
// alone does not tell such an end from the module's own exit(1).
export async function start({ module, is64, sys, args, env, preopens = [{ host: '/', guest: '/' }],
  moduleName = null, processes = true, installCode = true, engineStack = null, onMemory, packageImage, signal }) {
  let finished = false;
  let done;
  const result = new Promise((resolve) => { done = resolve; });
  let stopInterrupts = () => {};
  let linked = null;
  let failure = null;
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
    if (!finished) failure ??= error;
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
    signal?.throwIfAborted();
    if (!processes || sys.canSpawn === false) {
      env = ['JULIA_WASI_NO_SPAWN=1', ...environmentBytes(env).filter(
        (entry) => !entry.startsWith('JULIA_WASI_NO_SPAWN='))];
    }
    // The package image ABI uses the runtime's SjLj tag even if a particular leaf never throws.
    if (packageImage && !WebAssembly.Module.exports(module).some(
      ({ name, kind }) => name === '__c_longjmp' && kind === 'tag'))
      packageImage = undefined;
    linked = link(module, { is64, sys, args, env, moduleName, preopens, processes, installCode, packageImage,
      hostExtra: julia.imports });
    const image = splitImages.get(module);
    if (!image && imageMarker(module) !== null) throw new Error('compiled split image must come from loadImage()');
    imageData = image?.forInstance();
    engineStack = await engineStackHint(module, engineStack);
    instance = await WebAssembly.instantiate(module, linked.imports);
    if (instance.exports.memory) onMemory?.(instance.exports.memory);
    await imageData?.initialize(instance);
    linked.attach(instance);
    if (typeof instance.exports._start !== 'function') throw new Error('the module exports no _start function');
    julia.attach(instance, module, linked.moduleName);
    if (engineStack !== null) instance.exports.engine_stack(is64 ? BigInt(engineStack.bytes) : engineStack.bytes);
    signal?.throwIfAborted();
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
  return { instance, kernel, host, julia, done: result, stop: finish, instantiated, engineStack,
    get failure() { return failure; } };
}

// Everything from a description to a running module, in the realm that
// calls it. `config`: {module (URL), args, env, bundles: [{url, at}] (tar
// archives added to the MemFS below `at`), dirs (directories to create),
// files: [{path, text} or {path, url}], readOnly: [path] (MemFS subtrees
// protected after seeding, excluding mounted devices. Configured paths
// must have no symbolic links in any component. Links within the subtree
// are protected, and their targets keep their own protections), terminal
// ({cols, rows} or null), pid, engineStack (bytes; measured if absent), installCode (default true),
// downloadProxy (optional map of upstream origins to same-origin HTTP(S) prefixes),
// downloadOrigin (optional HTTP(S) origin for guest downloads, without redirects),
// packageBundle ({base, runtime, manifest}; see pkgimage-web.md),
// verifyImage (default true), persist: [{path, name, ...}] (directories kept
// in IndexedDB stores: idbfs.mjs mountPersistent's options, mounted before
// `dirs` and `files` are made)}. For atomic publication from TMPDIR, use
// {path: '/home/user', name: 'home', temporary: '/tmp'} with TMPDIR=/tmp.
// This second root shares the device and quota but stores no names.
// With both roots, seed: {path, name} on a mount installs the files under
// an absolute path into a child of the mount on first use. The original
// path becomes a symlink. Change name to seed a different version.
// `out(fd, u8)` receives output (u8 is only valid during the call).
// Returns {run, sys, fs, times,
// bundleBytes, engineStack, persist} once the module has started; times are
// milliseconds from the call (`instantiated`: when _start was called).
// `persist` holds the PersistentMounts; once the module has ended their
// pending changes are written and they are closed before run.done
// resolves. A failed final commit rejects run.done. Guest fsync returns
// before IndexedDB commits. Await each mount's flush() for durability.
// Without a `pid`, a module with a persistent mount gets one
// that differs from the previous session's on that store, so that the pid
// files that session left behind name a process that no longer exists.
export async function boot(config, out, { fetchAsset = globalThis.fetch, digest, onMemory, signal } = {}) {
  const t0 = performance.now();
  const times = {};
  const mark = (what) => { times[what] = Math.round(performance.now() - t0); };
  const fs = new MemFS({ uid: 0, gid: 0 });
  const abort = new AbortController();
  const loading = signal ? AbortSignal.any([signal, abort.signal]) : abort.signal;
  const persist = [];
  try {
    loading.throwIfAborted();
    const env = environmentBytes(config.env ?? {});
    const depot = env.find(entry => entry.startsWith('JULIA_DEPOT_PATH='))?.slice('JULIA_DEPOT_PATH='.length);
    const identify = Boolean((config.packageBundle || config.packageService) && depot !== '');
    const loaded = loadImage(config.module, { verify: config.verifyImage, signal: loading, fetchAsset, digest, identify });
    loaded.catch(() => {});
    if (config.persist?.length && typeof document !== 'undefined') navigator.storage?.persist?.().catch(() => {});
    let dev = 2;
    for (const p of config.persist ?? []) {
      const note = (e) => out(2, new TextEncoder().encode(`host: ${p.path}: ${e.message}\n`));
      persist.push(await mountPersistent(fs, p.path, { dev: dev++, ...p, onEvent: note }));
      mark(`mounted ${p.path}`);
    }
    let bundleBytes = 0;
    await Promise.all((config.bundles ?? []).map(async ({ url, at }) => {
      const r = await fetchAsset(url, { signal: loading });
      if (!r.ok) throw new Error(`${url}: ${r.status}`);
      const tar = new Uint8Array(await r.arrayBuffer());
      bundleBytes += tar.length;
      mark(`fetched ${url}`);
      const { files } = addTar(fs, tar, at);
      mark(`unpacked ${files} files from ${url}`);
    }));
    for (const d of config.dirs ?? []) if (!fs.seedConflict(d)) fs.mkdirSync(d, { recursive: true });
    const readFile = async ({ path, text, url }) => {
      if (url === undefined) return new TextEncoder().encode(text);
      const r = await fetchAsset(url, { signal: loading });
      if (!r.ok) throw new Error(`${path}: ${url}: ${r.status}`);
      return new Uint8Array(await r.arrayBuffer());
    };
    let files = config.files ?? [];
    for (const { path: home, temporary, seed } of config.persist ?? []) {
      if (!seed) continue;
      const { path, name } = seed;
      if (!temporary || !name || name.includes('/') || name === '.' || name === '..' ||
          !path.startsWith('/') || path.endsWith('/') || path.split('/').includes('..'))
        throw new TypeError('expected a temporary mount, a seed directory and a storage name');
      const target = `${home}/${name}`;
      const members = files.filter(f => f.path.startsWith(path + '/'));
      if (!members.length) throw new Error(`no files to seed at ${path}`);
      files = files.filter(f => !f.path.startsWith(path + '/'));
      fs.mkdirSync(path.slice(0, path.lastIndexOf('/')) || '/', { recursive: true });
      fs.symlinkSync(target, path);
      if (fs.walk(target, false, 'seed', { rejectSymlinks: true }).node) {
        if (!fs.statSync(target).isDirectory()) throw new Error(`expected directory at ${target}`);
        continue;
      }
      // Only a complete tree may be visible on the next boot.
      const start = performance.now();
      const staging = `${temporary}/${name}`;
      fs.mkdirSync(staging);
      for (const f of members) {
        const suffix = f.path.slice(path.length);
        if (suffix.split('/').includes('..')) throw new TypeError('invalid seed member');
        fs.addFile(staging + suffix, await readFile(f));
      }
      fs.renameSync(staging, target);
      times[`seeded ${members.length} files at ${path}`] = Math.round(performance.now() - start);
    }
    for (const file of files) {
      fs.addFile(file.path, await readFile(file));
    }
    const image = await loaded;
    mark('compiled');
    let activeEnv = env;
    let packageImage;
    if (identify && !config.packageBundle) {
      try {
        if (image.bootIdentityError) throw image.bootIdentityError;
        if (!image.bootIdentity) throw new Error('no boot module identity');
        const { webDemand } = await import('./pkgimage-fetch-web.mjs');
        packageImage = webDemand(config.packageService, fs, { boot: image.bootIdentity, signal, fetchAsset });
      } catch (error) {
        loading.throwIfAborted();
        out(2, new TextEncoder().encode(`host: package service skipped: ${error.message}\n`));
      }
    } else if (identify) {
      try {
        if (image.bootIdentityError) throw image.bootIdentityError;
        if (!image.bootIdentity) throw new Error('no boot module identity');
        const bundle = await readPackageBundle(config.packageBundle, {
          boot: image.bootIdentity, signal: loading, fetchAsset,
          digest: digest && (async bytes => hex(new Uint8Array(await digest(bytes)))),
        });
        bundle.mount(fs);
        activeEnv = [`JULIA_DEPOT_PATH=${depot ?? '~/.julia:'}:${packageDepot}`,
          ...env.filter(entry => !entry.startsWith('JULIA_DEPOT_PATH='))];
        packageImage = bundle.lookup;
        mark('mounted package bundle');
      } catch (error) {
        loading.throwIfAborted();
        out(2, new TextEncoder().encode(`host: package bundle skipped: ${error?.message ?? error}\n`));
      }
    }
    for (const path of config.readOnly ?? []) fs.protect(path);
    const session = persist.find((m) => m.persistent)?.session;
    const sys = webSystem({
      downloadProxy: config.downloadProxy, downloadOrigin: config.downloadOrigin,
      fs, terminal: config.terminal ?? null, pid: config.pid ?? (session ? 100 + (session % 1000000) : 1),
      stdout: (u8) => out(1, u8), stderr: (u8) => out(2, u8),
    });
    const run = await start({ ...image, sys, args: config.args, env: activeEnv, packageImage,
      installCode: config.installCode, engineStack: config.engineStack ?? null, onMemory, signal: loading });
    times.instantiated = Math.round(run.instantiated - t0);
    const split = splitImages.get(image.module);
    if (split) times[`placed ${split.count} image data chunks`] = times.instantiated;
    mark('first suspension');
    run.done = run.done.finally(() => closeMounts(persist));
    return { run, sys, fs, times, bundleBytes, engineStack: run.engineStack, persist };
  } catch (e) {
    try { await closeMounts(persist); }
    catch (storage) { throw new AggregateError([e, storage], `${e}: ${storage}`); }
    throw e;
  } finally {
    abort.abort();
  }
}

async function closeMounts(mounts) {
  const results = await Promise.allSettled(mounts.map((m) => m.close()));
  const failure = results.find((r) => r.status === 'rejected');
  if (failure) throw new Error(`final store commit failed: ${failure.reason}`, { cause: failure.reason });
}
