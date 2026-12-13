// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { createReadStream, readFileSync, statSync } from 'node:fs';
import { createServer } from 'node:http';
import { join } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const [wasm] = process.argv.slice(2);
const { chromium } = await import(pathToFileURL(process.env.PLAYWRIGHT).href);
const anchor = fileURLToPath(new URL('../..', import.meta.url));
const fixture = fileURLToPath(new URL('.', import.meta.url));
const packaging = JSON.parse(readFileSync('packaging.json'));
const input = JSON.parse(readFileSync('bundle.json'));
const probe = readFileSync(join(fixture, 'probe.jl'), 'utf8');
const jitstats = readFileSync(join(anchor, 'test/guest-jit-repl/jitstats.jl'), 'utf8');
const config = {
  bundles: [{ url: '/stdlib.tar', at: '/' }],
  files: [
    { path: '/probe.jl', text: probe },
    { path: '/jitstats.jl', text: jitstats },
    ...['Project.toml', 'Manifest.toml'].map(file => ({ path: '/project/' + file, text: readFileSync(join('project', file), 'utf8') })),
  ],
  persist: [{ path: '/home', name: 'pkgimage-fixture-home' }],
  terminal: { cols: 80, rows: 24 },
  env: {
    HOME: '/home', JULIA_DEPOT_PATH: '/home/depot:', JULIA_LOAD_PATH: '/project:@stdlib',
    JULIA_PKG_OFFLINE: 'true', JULIA_PKG_SERVER: 'http://127.0.0.1:9',
    http_proxy: 'http://127.0.0.1:9', https_proxy: 'http://127.0.0.1:9', all_proxy: 'http://127.0.0.1:9',
    HTTP_PROXY: 'http://127.0.0.1:9', HTTPS_PROXY: 'http://127.0.0.1:9', ALL_PROXY: 'http://127.0.0.1:9',
    no_proxy: '127.0.0.1,localhost', NO_PROXY: '127.0.0.1,localhost',
  },
  packageBundle: input.bundle,
};
const { sources } = JSON.parse(readFileSync(join('blobs', input.bundle.manifest.sha256)));
const fallback = {
  ...config,
  files: [...config.files, { path: '/fallback.jl', text: readFileSync(join(fixture, 'fallback.jl'), 'utf8') },
    ...sources.map(({ path, sha256 }) => ({ path: '/fallback-depot/' + path, text: readFileSync(join('blobs', sha256), 'utf8') }))],
  env: { ...config.env, JULIA_DEPOT_PATH: '/home/depot::/fallback-depot' },
};

let packageRequests = 0;
let carrierRequests = 0;
let offlineRequests = 0;
let offline = false;
let refreshed = false;
const server = createServer((req, res) => {
  const { pathname } = new URL(req.url, 'http://127.0.0.1');
  res.setHeader('Cross-Origin-Opener-Policy', 'same-origin');
  res.setHeader('Cross-Origin-Embedder-Policy', 'require-corp');
  res.setHeader('Cross-Origin-Resource-Policy', 'same-origin');
  res.setHeader('Cache-Control', 'no-store');
  const respond = (type, body) => res.writeHead(200, { 'Content-Type': type }).end(body);
  if (offline) {
    if (pathname !== '/offline.mjs') {
      ++offlineRequests;
      console.log('unexpected offline HTTP request for ' + pathname);
    }
    res.writeHead(503).end();
    return;
  }
  if (pathname === '/') {
    respond('text/html', '<!doctype html><meta charset="utf-8"><title>Package image store fixture</title>');
  } else if (pathname === '/favicon.ico') {
    res.writeHead(204).end();
  } else if (pathname === '/offline.mjs') {
    respond('text/javascript', readFileSync(join(fixture, 'offline.mjs')));
  } else if (pathname === '/stdlib.tar') {
    res.writeHead(200, { 'Content-Type': 'application/x-tar', 'Content-Length': statSync('stdlib.tar').size });
    const data = createReadStream('stdlib.tar');
    data.on('error', () => res.destroy());
    res.on('close', () => data.destroy());
    data.pipe(res);
  } else if (pathname.startsWith('/h/') && /^\/h\/[\w./-]+\.mjs$/.test(pathname)) {
    respond('text/javascript', readFileSync(join(anchor, pathname.slice(3))));
  } else if (pathname === '/carriers/packaging.json') {
    const carriers = { ...packaging.carriers };
    if (refreshed) delete carriers['carrier-refresh.wasm'];
    respond('application/json', JSON.stringify({ ...packaging, carriers }));
  } else if (pathname.startsWith('/carriers/')) {
    const file = pathname.slice('/carriers/'.length);
    const piece = packaging.code.pieces.findIndex(piece => piece.file === file);
    if (piece < 0) { res.writeHead(404).end(); return; }
    ++carrierRequests;
    const start = packaging.code.pieces.slice(0, piece).reduce((sum, p) => sum + p.length, 0);
    const { length } = packaging.code.pieces[piece];
    res.writeHead(200, { 'Content-Type': 'application/wasm', 'Content-Length': length });
    const data = createReadStream(wasm, { start, end: start + length - 1 });
    data.on('error', () => res.destroy());
    res.on('close', () => data.destroy());
    data.pipe(res);
  } else if (/^\/blobs\/[0-9a-f]{64}$/.test(pathname)) {
    ++packageRequests;
    try { respond('application/octet-stream', readFileSync(pathname.slice(1))); }
    catch (error) { res.writeHead(404).end(); }
  } else {
    res.writeHead(404).end();
  }
});
await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
let browser;
try {
  assert.equal(statSync(wasm).size, packaging.code.size);
  browser = await chromium.launch({ executablePath: process.env.BROWSER, args: [
    '--no-proxy-server', '--host-resolver-rules=MAP * ~NOTFOUND, EXCLUDE 127.0.0.1, EXCLUDE localhost',
  ] });
  console.log('Chromium ' + browser.version());
  const context = await browser.newContext();
  const page = await context.newPage();
  page.on('console', message => console.log(message.text()));
  await page.goto('http://127.0.0.1:' + server.address().port);
  await page.evaluate(async () => { await navigator.serviceWorker.register('/offline.mjs', { type: 'module' }); });
  await page.waitForFunction(() => navigator.serviceWorker.controller !== null);
  await page.evaluate(async ({ config, fallback, ji, runtimeSize }) => {
    const { browserStorage } = await import('/h/web-store.mjs');
    const { addTar, MemFS } = await import('/h/memfs.mjs');
    window.startGuest = async function (mode, skipped, overrides) {
      const packaging = new URL('/carriers/packaging.json', location.href).href;
      const storage = browserStorage({ packaging, cacheName: 'fixture-carriers' });
      const worker = mode === 'digest'
        ? new Worker('/h/test/guest-pkgimage-web/digest-worker.mjs?runtimeSize=' + runtimeSize, { type: 'module' })
        : storage.openWorker();
      if (mode === 'digest') worker.postMessage({ type: 'load-package', packaging, cacheName: 'fixture-carriers' });
      const decode = new TextDecoder();
      const expected = (skipped ? 'source sum=333833500' : 'compiled sum=333833500 requests=0') + ' mode=' + mode;
      let out = '', start, timer;
      const guest = new Promise((resolve, reject) => {
        timer = setTimeout(() => reject(new Error(`guest startup timed out\n${out}`)), 120_000);
        worker.addEventListener('error', event => reject(new Error(event.message)));
        worker.addEventListener('message', ({ data }) => {
          if (data.type === 'loader-ready') worker.postMessage({ type: 'start', config: {
            ...(skipped ? fallback : config), ...overrides, args: ['julia', '--startup-file=no', '--compile=no', '--pkgimages=existing',
              '--compiled-modules=existing', skipped ? '/fallback.jl' : '/probe.jl', '/wasi-package-depot/' + ji, mode],
          } });
          else if (data.type === 'error') reject(new Error(data.message));
          else if (data.type === 'exit') reject(new Error(`guest exited ${data.code}\n${out}`));
          else if (data.type === 'started') start = data.times;
          else if (data.type === 'out') out += decode.decode(data.bytes, { stream: true });
          if (start && out.includes(expected)) {
            if (Object.hasOwn(start, 'mounted package bundle') === Boolean(skipped))
              reject(new Error(`unexpected package bundle mount state\n${out}`));
            const notices = out.split('\n').filter(line => line.startsWith('host: package bundle skipped: '));
            if (skipped ? notices.length !== 1 || !notices[0].includes(skipped) : notices.length)
              reject(new Error(`unexpected package bundle diagnostics\n${out}`));
            resolve();
          }
        });
      });
      try { await guest; }
      finally {
        clearTimeout(timer);
        if (mode === 'digest') worker.terminate();
        else if (skipped) storage.stop();
      }
      console.log(out.trim());
      if (!skipped) window.storage = storage;
    };
    window.homeTar = async function () {
      await storage.flush();
      const tar = await storage.exportTar();
      const fs = new MemFS();
      addTar(fs, tar);
      const note = fs.node('/project.txt', false, 'check').data;
      if (new TextDecoder().decode(note) !== 'project state' || fs.walk('/wasi-package-depot', false, 'check').node)
        throw new Error('unexpected home tar contents');
      if ((await storage.stats())[0].files !== 1) throw new Error('package files leaked into IndexedDB home');
      return Array.from(tar);
    };
    window.setShellOffline = offline => new Promise(resolve => {
      const { port1, port2 } = new MessageChannel();
      port1.onmessage = ({ data }) => { port1.close(); resolve(data); };
      navigator.serviceWorker.controller.postMessage({ offline }, [port2]);
    });
  }, { config, fallback, ji: input.ji, runtimeSize: packaging.code.size });

  await page.evaluate(() => window.startGuest('cold'));
  assert.ok(packageRequests > 0);
  assert.equal(carrierRequests, packaging.code.pieces.length);
  const firstUsage = await page.evaluate(({ runtime }) => storage.packageCacheUsage(runtime), input.bundle);
  assert.equal(firstUsage.bundles, 1);
  assert.ok(firstUsage.bytes > input.chunk.length);
  const firstHome = await page.evaluate(() => window.homeTar());

  refreshed = true;
  const refresh = await page.evaluate(async ({ runtime, retired }) => {
    const { CarrierCache } = await import('/h/web-carriers.mjs');
    const url = new URL('/carriers/packaging.json', location.href);
    const carrier = new CarrierCache(url, 'fixture-carriers');
    const cache = await caches.open(carrier.name);
    await cache.put(carrier.key(retired), new Response('retired carrier'));
    const { carriers } = await (await fetch(url)).json();
    await carrier.open(carriers);
    return { retired: !!(await cache.match(carrier.key(retired))), package: await storage.packageCacheUsage(runtime) };
  }, { runtime: input.bundle.runtime, retired: packaging.carriers['carrier-refresh.wasm'] });
  assert.deepEqual(refresh, { retired: false, package: firstUsage });
  console.log('carrier refresh pruned the retired carrier and preserved package usage');

  const before = { packageRequests, carrierRequests };
  await page.evaluate(() => storage.stop());
  assert.equal(await page.evaluate(() => window.setShellOffline(true)), true);
  offline = true;
  await context.setOffline(true);
  await page.evaluate(() => window.startGuest('warm'));
  assert.deepEqual({ packageRequests, carrierRequests }, before);
  assert.equal(offlineRequests, 0);
  assert.deepEqual(await page.evaluate(() => window.homeTar()), firstHome);
  console.log('new offline worker reused verified package bytes and restored the home tar');

  const reset = await page.evaluate(async ({ runtime }) => {
    const { PackageImageCache } = await import('/h/pkgimage-web-cache.mjs');
    const other = new PackageImageCache('f'.repeat(64));
    const otherCache = await caches.open(other.name);
    await otherCache.put(other.blob('0'.repeat(64)), new Response('other', { headers: { 'content-length': 5 } }));
    const before = (await (await caches.open('fixture-carriers')).keys()).length;
    const cleared = await storage.clearPackageCache(runtime);
    const usage = await storage.packageCacheUsage(runtime);
    const after = (await (await caches.open('fixture-carriers')).keys()).length;
    const otherUsage = await storage.packageCacheUsage('f'.repeat(64));
    await other.clear();
    return { before, after, cleared, usage, otherUsage };
  }, input.bundle);
  assert.deepEqual(reset, { before: packaging.code.pieces.length, after: packaging.code.pieces.length,
    cleared: true, usage: { bytes: 0, bundles: 0 }, otherUsage: { bytes: 5, bundles: 0 } });
  assert.deepEqual(await page.evaluate(() => window.homeTar()), firstHome);
  console.log(`cleared ${firstUsage.bytes} package bytes and preserved carriers and home export`);
  await page.evaluate(() => storage.stop());
  await context.setOffline(false);
  offline = false;
  assert.equal(await page.evaluate(() => window.setShellOffline(false)), false);
  const beforeDigestFailure = packageRequests;
  await page.evaluate(() => window.startGuest('digest', 'injected boot digest failure'));
  assert.equal(packageRequests, beforeDigestFailure);
  const secondTab = await context.newPage();
  await secondTab.goto('http://127.0.0.1:' + server.address().port);
  const admit = async ({ input, pause }) => {
    const { readPackageBundle } = await import('/h/pkgimage-web.mjs');
    await readPackageBundle(input.bundle, {
      boot: input.boot,
      fetchAsset: async (url, init) => {
        if (pause && !window.resumeAdmission) await new Promise(resolve => { window.resumeAdmission = resolve; });
        return fetch(url, init);
      },
    });
  };
  const beforeConcurrent = packageRequests;
  const firstAdmission = page.evaluate(admit, { input, pause: true });
  firstAdmission.catch(() => {});
  await page.waitForFunction(() => window.resumeAdmission !== undefined);
  const secondAdmission = secondTab.evaluate(admit, { input });
  secondAdmission.catch(() => {});
  await secondTab.waitForFunction(async runtime =>
    (await navigator.locks.query()).pending.some(lock => lock.name.endsWith(runtime)), input.bundle.runtime);
  await page.evaluate(() => window.resumeAdmission());
  await Promise.all([firstAdmission, secondAdmission]);
  assert.equal(packageRequests - beforeConcurrent, before.packageRequests);
  await secondTab.close();
  console.log('two tabs admitting concurrently made one network read per unique package blob');
  await page.evaluate(files => window.startGuest('collision', 'package depot already exists at /wasi-package-depot', {
    files,
    persist: [{ path: '/home', name: 'pkgimage-fixture-seed-home', temporary: '/seed-tmp',
      seed: { path: '/wasi-package-depot', name: 'fixture-seed' } }],
  }), [...fallback.files, { path: '/wasi-package-depot/marker.txt', text: 'seed state' }]);
  await page.evaluate(async (input) => {
    const { PackageImageCache } = await import('/h/pkgimage-web-cache.mjs');
    const { readPackageBundle, packageDepot } = await import('/h/pkgimage-web.mjs');
    const { MemFS } = await import('/h/memfs.mjs');
    const storage = new PackageImageCache(input.bundle.runtime);
    const read = options => readPackageBundle(input.bundle, { boot: input.boot, ...options });
    const verify = (ok, message) => { if (!ok) throw new Error(message); };
    const missing = () => Promise.reject(new Error('fixture network unavailable'));
    async function rejects(pattern, options) {
      const fs = new MemFS();
      try {
        (await read(options)).mount(fs);
        throw new Error('invalid package bundle was mounted');
      } catch (error) {
        verify(pattern.test(String(error)), String(error));
        verify(!fs.walk(packageDepot, false, 'check').node, 'rejection exposed a partial depot');
      }
    }

    let cache = await caches.open(storage.name);
    const sourceKey = storage.blob(input.source.sha256);
    const chunkKey = storage.blob(input.chunk.sha256);
    const original = await cache.match(sourceKey);
    await cache.put(chunkKey, new Response(new Uint8Array(input.chunk.length - 1)));
    await rejects(/network unavailable/, { fetchAsset: missing });
    verify(!(await cache.match(storage.receipt(input.bundle.manifest.sha256))), 'partial closure retained a receipt');
    await rejects(/network unavailable/, { fetchAsset: missing });
    await rejects(/short package image blob/, {
      fetchAsset: (url, init) => url.pathname.endsWith(input.chunk.sha256)
        ? new Response(new Uint8Array(input.chunk.length - 1), { headers: { 'content-type': 'application/octet-stream' } })
        : fetch(url, init),
    });

    await read();
    const wrongSource = (await original.text()).replace('const BIAS = 0', 'const BIAS = 1');
    verify(wrongSource.length === input.source.length, 'mixed source fixture size mismatch');
    await cache.put(sourceKey, new Response(wrongSource));
    await rejects(/network unavailable/, { fetchAsset: missing });
    await rejects(/wrong package image blob/, {
      fetchAsset: (url, init) => url.pathname.endsWith(input.source.sha256)
        ? new Response(wrongSource, { headers: { 'content-type': 'application/octet-stream' } })
        : fetch(url, init),
    });
    console.log('truncated, orphaned and mixed package blobs rejected before mount');

    await storage.clear();
    const source = globalThis.caches;
    const cacheDescriptor = Object.getOwnPropertyDescriptor(globalThis, 'caches');
    Object.defineProperty(globalThis, 'caches', { configurable: true, get() {
      throw new DOMException('fixture denied Cache Storage', 'SecurityError');
    } });
    try {
      const fs = new MemFS();
      (await read()).mount(fs);
      verify(fs.node(packageDepot + '/' + input.ji, false, 'check').readOnly, 'denied storage blocked immutable mount');
    } finally {
      if (cacheDescriptor) Object.defineProperty(globalThis, 'caches', cacheDescriptor);
      else delete globalThis.caches;
    }
    const originalPut = Cache.prototype.put;
    let writes = 0;
    Cache.prototype.put = function (...args) {
      if (++writes === 2) return Promise.reject(new DOMException('fixture quota', 'QuotaExceededError'));
      return originalPut.apply(this, args);
    };
    try {
      const fs = new MemFS();
      (await read()).mount(fs);
      verify(fs.node(packageDepot + '/' + input.source.path, false, 'check').readOnly, 'quota blocked immutable mount');
      verify((await storage.usage()).bundles === 0, 'quota failure wrote a receipt');
    } finally {
      Cache.prototype.put = originalPut;
    }
    verify(globalThis.caches === source, 'storage restore failed');
    await rejects(/network unavailable/, { fetchAsset: missing });
    console.log('denied Cache Storage and quota failure used memory only');

    const controller = new AbortController();
    let cancelled = false;
    const loading = read({
      signal: controller.signal,
      fetchAsset: (url, init) => {
        if (!url.pathname.endsWith(input.chunk.sha256)) return fetch(url, init);
        return new Response(new ReadableStream({
          pull() { controller.abort(); },
          cancel() { cancelled = true; },
        }), { headers: { 'content-type': 'application/octet-stream' } });
      },
    });
    await loading.then(() => { throw new Error('aborted bundle was returned'); }, error => {
      verify(error.name === 'AbortError', String(error));
    });
    verify(cancelled && (await storage.usage()).bundles === 0, 'cancelled stream left a receipt');
    await storage.clear();
    console.log('cancelled transfer released its stream and published no receipt');

    const worker = new Worker('/h/test/guest-pkgimage-web/publication-worker.mjs', { type: 'module' });
    let timer;
    try {
      await new Promise((resolve, reject) => {
        timer = setTimeout(() => reject(new Error('worker did not begin publication')), 10_000);
        worker.onerror = event => reject(new Error(event.message));
        worker.onmessage = ({ data }) => data === 'publication paused' ? resolve() : reject(new Error(data));
        worker.postMessage(input);
      });
    } finally {
      clearTimeout(timer);
      worker.terminate();
    }
    const orphaned = await storage.usage();
    verify(orphaned.bytes > 0 && orphaned.bundles === 0, 'terminated worker left no orphan or published a receipt');
    await rejects(/network unavailable/, { fetchAsset: missing });
    (await read()).mount(new MemFS());
    verify((await storage.usage()).bundles === 1, 'admission did not recover after worker termination');
    await storage.clear();
    console.log('terminated worker left only unreceipted blobs and the next admission recovered');
  }, input);
  console.log('browser package image store passed');
} finally {
  await browser?.close();
  await new Promise(resolve => server.close(resolve));
}
