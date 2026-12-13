// This file is a part of Julia. License is MIT: https://julialang.org/license

import { decodeRecord, limits, sha256 } from './pkgimage-format.mjs';
import { fixedHex, requireImage, uint } from './pkgimage-wire.mjs';
import { packageImage } from './pkgimage-load.mjs';
import { PackageImageCache, packageBundleLimit, readPackageBody } from './pkgimage-web-cache.mjs';

export const packageDepot = '/wasi-package-depot';

function byteRef({ length, sha256 }, limit, min = 1) {
  return { length: uint(length, limit, min), sha256: fixedHex(sha256, 32) };
}

async function verifiedBytes(response, ref, digest, signal) {
  const bytes = await readPackageBody(response, ref.length, 'package image blob ' + ref.sha256, signal);
  requireImage(await digest(bytes) === ref.sha256, 'HASH', 'wrong package image blob ' + ref.sha256);
  signal?.throwIfAborted();
  return bytes;
}

async function readBundle(pin, expectedRuntime, boot, read, digest, signal, request) {
  const assets = new Map();
  let total = 0;
  async function get(ref, limit, min) {
    ref = byteRef(ref, limit, min);
    let bytes = assets.get(ref.sha256);
    if (bytes) {
      requireImage(bytes.length === ref.length, 'LENGTH', 'conflicting package image sizes');
    } else {
      total += ref.length;
      requireImage(total <= packageBundleLimit, 'LIMIT', 'package bundle too large');
      signal?.throwIfAborted();
      bytes = await verifiedBytes(await read(ref), ref, digest, signal);
      assets.set(ref.sha256, bytes);
    }
    return bytes;
  }

  const bundle = JSON.parse(new TextDecoder('utf-8', { fatal: true }).decode(await get(pin, limits.metadata)));
  requireImage(bundle?.version === 1 || (bundle?.version === 2 && bundle.dependency),
    'SCHEMA', 'invalid package bundle');
  requireImage(bundle.runtime?.sha256 === expectedRuntime, 'RUNTIME', 'wrong package bundle runtime');
  requireImage(request === undefined || bundle.request?.sha256 === request, 'REQUEST', 'wrong bundle graph');
  const runtimeRecord = await get(bundle.runtime, limits.metadata);
  const runtime = decodeRecord('runtime', runtimeRecord);
  requireImage(!runtime.split && runtime.code.length === boot?.length && runtime.code.sha256 === boot.sha256,
    'RUNTIME', 'wrong boot module');
  const dirs = new Set();
  const files = new Map();
  let projected = 0;
  async function pair(entry) {
    const manifestRecord = await get(entry.image, limits.metadata);
    const manifest = decodeRecord('manifest', manifestRecord);
    requireImage(manifest.request === entry.request?.sha256 && manifest.runtime === expectedRuntime,
      'REQUEST', 'package bundle records disagree');

    const jiPath = entry.ji;
    const provider = manifest.providers[0]?.name;
    requireImage(typeof jiPath === 'string' && !/[^A-Za-z0-9_./]/.test(jiPath) &&
      /^compiled\/v[0-9]+\.[0-9]+\/[A-Za-z0-9_]+\/[A-Za-z0-9]+_[A-Za-z0-9][A-Za-z0-9_]*\.ji$/.test(jiPath) &&
      jiPath.split('/')[2] === provider, 'PATH', 'invalid package cache path');
    requireImage(!files.has(jiPath), 'PATH', 'duplicate package cache path');
    projected += manifest.ji.length;
    requireImage(Array.isArray(entry.sources) && entry.sources.length > 0 && entry.sources.length <= limits.list,
      'SCHEMA', 'invalid package sources');
    for (const source of entry.sources) {
      const path = source?.path;
      requireImage(typeof path === 'string' && path.length <= limits.string &&
        path.startsWith('packages/' + provider + '/') && path.split('/').length >= 4 &&
        path.split('/').every(part => part && !/[^A-Za-z0-9_.+-]/.test(part) && part !== '.' && part !== '..') &&
        !files.has(path) && !dirs.has(path), 'PATH', 'invalid or duplicate package source path');
      for (let at = path.indexOf('/'); at !== -1; at = path.indexOf('/', at + 1)) {
        const dir = path.slice(0, at);
        requireImage(!files.has(dir), 'PATH', 'package source path is already a file');
        dirs.add(dir);
      }
      const bytes = await get(source, packageBundleLimit, 0);
      projected += bytes.length;
      requireImage(projected <= packageBundleLimit, 'LIMIT', 'package depot too large');
      files.set(path, bytes);
    }

    const requestRecord = await get(entry.request, limits.metadata);
    const ji = await get(manifest.ji, limits.ji);
    const chunks = [];
    for (const ref of manifest.chunks) chunks.push(await get(ref, limits.chunk));
    files.set(jiPath, ji);
    return { requestRecord, manifestRecord, ji, chunks };
  }

  const parent = await pair(bundle);
  const dependency = bundle.version === 2 ? await pair(bundle.dependency) : undefined;
  const lookup = await packageImage({ runtimeRecord, ...parent, dependency, digest,
    expectedRuntime, expectedRequest: bundle.request.sha256, expectedManifest: bundle.image.sha256 });
  signal?.throwIfAborted();
  return { assets, files, lookup };
}

export async function readPackageBundle({ base, runtime, manifest, request }, {
  boot, signal, digest = sha256, fetchAsset = globalThis.fetch, storage, offline = false,
} = {}) {
  const url = new URL(base, globalThis.location?.href);
  requireImage((globalThis.location ? url.origin === globalThis.location.origin : url.hostname === '127.0.0.1') &&
    /^https?:$/.test(url.protocol) && url.pathname.endsWith('/') && !url.search && !url.hash &&
    !url.username && !url.password, 'URL', 'expected a same-origin package blob directory');
  const pin = byteRef(manifest, limits.metadata);
  storage ??= new PackageImageCache(runtime, url.origin);
  const receipt = storage.receipt(pin.sha256);
  const verify = read => readBundle(pin, runtime, boot, read, digest, signal, request);
  async function cached(cache) {
    if (!cache) return;
    try {
      const ready = await cache.match(receipt);
      if (ready) {
        await ready.body?.cancel();
        const hit = await verify(ref => cache.match(storage.blob(ref.sha256)));
        await storage.publish(cache, pin.sha256, hit.assets, signal, true);
        return hit;
      }
    } catch (error) {
      signal?.throwIfAborted();
      if (error?.code === 'RUNTIME') throw error;
      try { await cache.delete(receipt); } catch {}
    }
  }

  async function download() {
    requireImage(!offline, 'OFFLINE', 'no complete local bundle');
    return verify(async ref => {
      const response = await fetchAsset(new URL(ref.sha256, url), {
        signal, cache: 'no-store', credentials: 'omit', redirect: 'error', referrerPolicy: 'no-referrer',
      });
      const type = response.headers.get('content-type')?.split(';')[0].trim().toLowerCase();
      if (response.status !== 200 || type !== 'application/octet-stream') {
        response.body?.cancel().catch(() => {});
        throw new Error(`package image blob ${ref.sha256}: HTTP ${response.status} or wrong media type`);
      }
      return response;
    });
  }

  let verified = await storage.use(signal, async cache => {
    const hit = await cached(cache);
    if (hit || request !== undefined) return hit;
    const pinned = await download();
    if (cache) await storage.publish(cache, pin.sha256, pinned.assets, signal, false);
    return pinned;
  });
  if (!verified) {
    verified = await download();
    await storage.use(signal, cache => cache && storage.publish(cache, pin.sha256, verified.assets, signal, false));
  }
  const { files, lookup } = verified;
  return Object.freeze({
    lookup,
    caches() {
      signal?.throwIfAborted();
      return Array.from(files).filter(([path]) => path.startsWith('compiled/'))
        .map(([path, bytes]) => [path, bytes.slice()]);
    },
    mount(fs) {
      signal?.throwIfAborted();
      if (fs.walk(packageDepot, false, 'package depot').node) throw new Error(`package depot already exists at ${packageDepot}`);
      const copies = Array.from(files, ([path, bytes]) => [path, bytes.slice()]);
      for (const [path, bytes] of copies) fs.addFile(packageDepot + '/' + path, bytes);
      fs.protect(packageDepot);
    },
  });
}
