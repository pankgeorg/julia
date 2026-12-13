// This file is a part of Julia. License is MIT: https://julialang.org/license

import { fixedHex, MiB, requireImage } from './pkgimage-wire.mjs';

export const packageCachePrefix = 'julia-wasi-package-images-v1:';
export const packageBundleLimit = 128 * MiB;
const cacheLimit = 256 * MiB;
const maxReceipts = 16;

export async function readPackageBody(response, size, label, signal) {
  if (signal?.aborted) {
    response?.body?.cancel().catch(() => {});
    signal.throwIfAborted();
  }
  requireImage(response?.ok && response.body, 'READ', 'missing ' + label);
  const bytes = new Uint8Array(size);
  const reader = response.body.getReader();
  const cancel = () => reader.cancel(signal.reason).catch(() => {});
  signal?.addEventListener('abort', cancel, { once: true });
  let offset = 0;
  try {
    for (;;) {
      const { value, done } = await reader.read();
      signal?.throwIfAborted();
      if (done) break;
      requireImage(value.length <= size - offset, 'LENGTH', 'oversized ' + label);
      bytes.set(value, offset);
      offset += value.length;
    }
  } finally {
    signal?.removeEventListener('abort', cancel);
    reader.cancel().catch(() => {});
    reader.releaseLock();
  }
  requireImage(offset === size, 'LENGTH', 'short ' + label);
  return bytes;
}

export class PackageImageCache {
  constructor(runtime, origin = globalThis.location.origin) {
    this.name = packageCachePrefix + fixedHex(runtime, 32);
    this.base = new URL('/.julia-wasi-package-images/v1/', origin).href;
  }

  blob(hash) { return this.base + 'blob/' + hash; }
  receipt(hash) { return this.base + 'receipt/' + hash; }

  async locked(signal, operation, fallback) {
    let entered = false;
    try {
      signal?.throwIfAborted();
      return await navigator.locks.request(this.name, { signal }, () => {
        entered = true;
        let storage;
        try { storage = globalThis.caches; } catch {}
        return operation(storage);
      });
    } catch (error) {
      signal?.throwIfAborted();
      if (entered) throw error;
      return fallback();
    }
  }

  async use(signal, operation) {
    return this.locked(signal, async storage => {
      let cache;
      try { cache = await storage.open(this.name); } catch {}
      signal?.throwIfAborted();
      return operation(cache);
    }, () => operation(undefined));
  }

  async usage() {
    return this.locked(undefined, async storage => {
      const result = { bytes: 0, bundles: 0 };
      if (!storage || !(await storage.has(this.name))) return result;
      const cache = await storage.open(this.name);
      for (const key of await cache.keys()) {
        if (key.url.startsWith(this.blob(''))) {
          const response = await cache.match(key);
          result.bytes += Number(response?.headers.get('content-length')) || 0;
          await response?.body?.cancel();
        } else if (key.url.startsWith(this.receipt(''))) {
          ++result.bundles;
        }
      }
      return result;
    }, () => ({ bytes: 0, bundles: 0 }));
  }

  async clear() {
    return this.locked(undefined, storage => storage?.delete(this.name) ?? false, () => false);
  }

  async prune(cache, current, bytes, signal) {
    const keys = await cache.keys();
    const receipts = [];
    for (const key of keys) {
      signal?.throwIfAborted();
      if (!key.url.startsWith(this.receipt('')) || key.url === current) continue;
      const response = await cache.match(key);
      const time = Number(response?.headers.get('last-used'));
      const size = Number(response?.headers.get('bundle-bytes'));
      const length = Number(response?.headers.get('content-length'));
      // Receipt bodies contain only the blob digests referenced by the bundle.
      if (!response || !Number.isSafeInteger(length) || length < 64 || length > 1024 * 1024 ||
          !Number.isSafeInteger(size) || size <= 0 || size > packageBundleLimit || !time) {
        await response?.body?.cancel();
        await cache.delete(key);
        continue;
      }
      let hashes;
      try {
        const body = await readPackageBody(response, length, 'cache receipt', signal);
        hashes = new TextDecoder().decode(body).split('\n').map(hash => fixedHex(hash, 32));
      } catch {
        signal?.throwIfAborted();
        await cache.delete(key);
        continue;
      }
      receipts.push({ key, time, size, hashes });
    }
    receipts.sort((a, b) => b.time - a.time);
    const keep = new Set();
    let count = 1;
    for (const r of receipts) {
      signal?.throwIfAborted();
      if (count < maxReceipts && bytes + r.size <= cacheLimit) {
        ++count;
        bytes += r.size;
        for (const hash of r.hashes) keep.add(this.blob(hash));
      } else {
        await cache.delete(r.key);
      }
    }
    for (const key of keys) {
      signal?.throwIfAborted();
      if (key.url.startsWith(this.blob('')) && !keep.has(key.url)) await cache.delete(key);
    }
  }

  async publish(cache, pin, assets, signal, alreadyStored) {
    const key = this.receipt(pin);
    const hashes = [...assets.keys()].join('\n');
    const size = [...assets.values()].reduce((total, bytes) => total + bytes.length, 0);
    try {
      if (!alreadyStored) {
        await this.prune(cache, key, size, signal);
        for (const [hash, bytes] of assets) {
          signal?.throwIfAborted();
          await cache.put(this.blob(hash), new Response(bytes, { headers: { 'content-length': bytes.length } }));
        }
      }
      signal?.throwIfAborted();
      await cache.put(key, new Response(hashes, { headers: {
        'content-length': hashes.length, 'bundle-bytes': size, 'last-used': Date.now(),
      } }));
      if (signal?.aborted && !alreadyStored) await cache.delete(key);
    } catch {}
    signal?.throwIfAborted();
  }
}
