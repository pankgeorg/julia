// This file is a part of Julia. License is MIT: https://julialang.org/license

import { hex } from './image-data.mjs';
import { packageCachePrefix } from './pkgimage-web-cache.mjs';

export async function fetchPackaging(url) {
  const response = await fetch(url);
  if (!response.ok) throw new Error(`${url}: HTTP ${response.status}`);
  return response.json();
}

export class CarrierCache {
  constructor(packaging, name) {
    if (String(name).startsWith(packageCachePrefix)) throw new TypeError('reserved package image cache name');
    this.base = new URL('./', packaging);
    this.name = name;
  }

  key({ sha256 }) {
    return new URL(`stored/${sha256}.wasm`, this.base).href;
  }

  async open(carriers) {
    try {
      const storage = globalThis.caches;
      if (!storage) return null;
      const cache = await storage.open(this.name);
      const keep = this.sizes(carriers);
      for (const request of await cache.keys()) {
        if (!keep.has(request.url)) await cache.delete(request);
      }
      return cache;
    } catch {
      return null;
    }
  }

  sizes(carriers) {
    return new Map(Object.values(carriers).map((carrier) => [this.key(carrier), carrier.size]));
  }

  async bytes(packaging) {
    const storage = globalThis.caches;
    if (!storage || !(await storage.has(this.name))) return 0;
    const sizes = this.sizes((await fetchPackaging(packaging)).carriers);
    const entries = await Promise.all([...sizes].map(async ([url, size]) =>
      await storage.match(url, { cacheName: this.name }) ? size : 0));
    return entries.reduce((total, size) => total + size, 0);
  }

  async clear() {
    const storage = globalThis.caches;
    return storage ? storage.delete(this.name) : false;
  }
}

export function carrierReader(packaging, carriers, cacheName, digest, progress) {
  const storage = new CarrierCache(packaging, cacheName);
  const opened = cacheName == null ? null : storage.open(carriers);
  const hash = async (bytes) => hex(new Uint8Array(await digest(bytes)));

  async function readStored(cache, key, carrier) {
    if (!cache) return null;
    try {
      const response = await cache.match(key);
      if (!response) return null;
      const bytes = new Uint8Array(await response.arrayBuffer());
      if (bytes.length === carrier.size && await hash(bytes) === carrier.sha256) return bytes;
      await cache.delete(key);
    } catch {}
    return null;
  }

  async function stream(file, signal) {
    const carrier = carriers[file];
    const key = storage.key(carrier);
    const cache = await opened;
    const stored = await readStored(cache, key, carrier);
    signal?.throwIfAborted();
    if (stored) {
      progress(stored.length, true);
      return new Response(stored).body;
    }
    const response = await fetch(new URL(file, storage.base), { signal, cache: 'no-store' });
    if (!response.ok) throw new Error(`${file}: HTTP ${response.status}`);
    const saved = cache?.put(key, response.clone()).catch(() => {});
    return response.body.pipeThrough(new TransformStream({
      transform(chunk, out) {
        progress(chunk.length, false);
        out.enqueue(chunk);
      },
      flush: () => saved,
    }));
  }

  return async ({ file, offset, length }, signal) => {
    const body = await stream(file, signal);
    let pos = 0;
    return body.pipeThrough(new TransformStream({
      transform(chunk, out) {
        const start = Math.max(0, offset - pos);
        const end = Math.min(chunk.length, offset + length - pos);
        if (end > start) out.enqueue(chunk.subarray(start, end));
        pos += chunk.length;
      },
    }));
  };
}
