// This file is a part of Julia. License is MIT: https://julialang.org/license

import { boot } from '../../web-run.mjs';
import { PackageImageCache } from '../../pkgimage-web-cache.mjs';
import rejectInstallation from '../web/jit-reject.mjs';
import { witness } from './witness.mjs';

export async function run({ name, mode, project, entry, dependency, pin, boxes, traces, corrupt, leanData, mixed }) {
  const cache = new PackageImageCache(pin.runtime);
  const lean = mode === 'lean' || mode === 'lean-data';
  const skip = { wrong: 'wrong package bundle runtime', lean: 'wrong boot module', 'lean-data': 'wrong boot module',
    mixed: 'dependency manifest hash mismatch', corrupt: 'wrong package image blob ' + corrupt.sha256 }[mode];
  const saved = ['cold', 'warm', 'page'].includes(mode);
  const kind = saved ? 'code' : lean ? mode : skip ? 'source' : 'data';
  const entries = dependency ? [entry, dependency] : [entry];
  const probe = '/test/guest-pkgimage-browser/probe.jl';
  const files = [...project, { path: probe, url: new URL('./probe.jl', import.meta.url) },
    { path: '/test/guest-jit-repl/jitstats.jl', url: new URL('../guest-jit-repl/jitstats.jl', import.meta.url) }];
  if (skip) {
    for (const { sources } of entries)
      for (const { path, sha256 } of sources)
        files.push({ path: '/fallback/' + path, url: pin.base + sha256 });
  }
  if (mode === 'lean-data') files.push(leanData);
  const reject = mode === 'corrupt' || mode === 'mixed';
  if (reject) await cache.clear();
  if (mode === 'mixed') pin.manifest = mixed;
  if (mode === 'wrong') pin.runtime = '0'.repeat(64);
  const proxy = 'http://127.0.0.1:9';
  const config = {
    module: lean ? '/lean.wasm' : '/jit.wasm', packageBundle: pin, installCode: mode !== 'disabled',
    args: ['julia', '--startup-file=no', '--compile=no', '--compiled-modules=existing',
      lean ? '--pkgimages=no' : '--pkgimages=existing', probe, name, kind,
      ...entries.map(item => mode === 'lean-data' ? leanData.path : '/wasi-package-depot/' + item.ji)],
    env: {
      HOME: '/home', TMPDIR: '/tmp', JULIA_LOAD_PATH: '/project:@stdlib',
      JULIA_DEPOT_PATH: skip ? '/home/depot::/fallback' : '/home/depot:',
      JULIA_PKG_PRECOMPILE_AUTO: '0', JULIA_PKG_OFFLINE: 'true', JULIA_PKG_SERVER: proxy,
      http_proxy: proxy, https_proxy: proxy, all_proxy: proxy, HTTP_PROXY: proxy, HTTPS_PROXY: proxy, ALL_PROXY: proxy,
      no_proxy: '127.0.0.1,localhost', NO_PROXY: '127.0.0.1,localhost',
    },
    dirs: ['/home/depot', '/tmp'], bundles: [{ url: '/assets/stdlib.tar', at: '/' }], files,
  };
  const omit = { tag: '__c_longjmp', table: '__indirect_function_table' }[mode];
  let hidden = false;
  if (omit) {
    const { exports } = WebAssembly.Module;
    WebAssembly.Module.exports = module => exports(module).filter(item => {
      if (item.name !== omit) return true;
      hidden = true;
      return false;
    });
  }
  const metrics = { transferMs: 0, bytes: 0, hashMs: 0, bootHashMs: 0 };
  const check = witness(boxes);
  const decode = new TextDecoder();
  let output = '';
  const publish = PackageImageCache.prototype.publish;
  let admitted;
  PackageImageCache.prototype.publish = function (...args) {
    admitted = performance.now();
    return publish.apply(this, args);
  };
  const started = performance.now();
  const { run, times } = await boot(config, (_, bytes) => { output += decode.decode(bytes, { stream: true }); }, {
    onMemory() {
      if (mode === 'denied') rejectInstallation('csp');
    },
    async fetchAsset(url, options) {
      if (!url.pathname?.startsWith(pin.base)) return fetch(url, options);
      if (mode === 'warm') throw new Error('warm package transfer');
      const start = performance.now();
      const response = await fetch(url, options);
      const bytes = new Uint8Array(await response.arrayBuffer());
      metrics.transferMs += performance.now() - start;
      metrics.bytes += bytes.length;
      if (mode === 'corrupt' && url.pathname === pin.base + corrupt.sha256) bytes[0] ^= 1;
      return new Response(bytes, { status: response.status, headers: response.headers });
    },
    async digest(bytes) {
      const start = performance.now();
      const hash = await crypto.subtle.digest('SHA-256', bytes);
      metrics[bytes instanceof ArrayBuffer ? 'bootHashMs' : 'hashMs'] += performance.now() - start;
      return hash;
    },
  });
  PackageImageCache.prototype.publish = publish;
  if (admitted) metrics.verifyAndReadMs = admitted - started - times.compiled - metrics.transferMs;
  const exit = await run.done;
  if (exit || !output.includes('PASS ' + name + ' ' + kind) ||
      Object.hasOwn(times, 'mounted package bundle') === Boolean(skip) ||
      (skip && !output.includes('package bundle skipped: ' + skip)))
    throw new Error(name + ' ' + mode + ' exit=' + exit + '\n' + output);
  const activity = check(saved ? traces : []);
  if (mode === 'disabled' && (activity.lookups || activity.installs.length)) throw new Error('installer enabled');
  if ((omit && !hidden) || (mode === 'denied' && !activity.installs.includes(9)))
    throw new Error('fault not observed: ' + mode + ' ' + JSON.stringify(activity));
  const usage = await cache.usage();
  if ((mode === 'cold' && !metrics.bytes) || (saved && !usage.bundles) ||
      (reject && (usage.bundles || usage.bytes)))
    throw new Error('unexpected package cache state ' + JSON.stringify({ usage, metrics }));
  return { output: output.trim(), activity, metrics, usage, times };
}

if (typeof document === 'undefined') {
  self.onmessage = async ({ data }) => {
    try { postMessage(await run(data)); }
    catch (error) { postMessage({ error: String(error) + '\n' + error.stack }); }
  };
}
