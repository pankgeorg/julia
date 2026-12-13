// This file is a part of Julia. License is MIT: https://julialang.org/license

import { hex } from './image-data.mjs';
import { boot, errorText } from './web-run.mjs';
import { workerHandler } from './web-worker.mjs';
import { carrierReader, fetchPackaging } from './web-carriers.mjs';

function workerDigest() {
  if (globalThis.crypto?.subtle) return (bytes) => crypto.subtle.digest('SHA-256', bytes);

  const waiting = new Map();
  let next = 0;
  self.addEventListener('message', ({ data }) => {
    if (data.type !== 'digest-result') return;
    const call = waiting.get(data.id);
    if (!call) return;
    waiting.delete(data.id);
    if (data.error) call.reject(new Error(data.error));
    else call.resolve(data.digest);
  });
  return (data) => new Promise((resolve, reject) => {
    const id = ++next;
    const bytes = data instanceof ArrayBuffer ? data.slice(0)
      : new Uint8Array(data.buffer, data.byteOffset, data.byteLength).slice().buffer;
    postMessage({ type: 'digest', id, bytes }, [bytes]);
    waiting.set(id, { resolve, reject });
  });
}

function codeStream(pieces, read, signal) {
  const abort = new AbortController();
  const loading = signal ? AbortSignal.any([signal, abort.signal]) : abort.signal;
  const body = (i) => {
    const result = read(pieces[i], loading);
    result.catch(() => {});
    return result;
  };
  let i = 0, next = body(0), reader = null;
  return new ReadableStream({
    cancel(reason) {
      abort.abort(reason);
      reader?.cancel(reason).catch(() => {});
    },
    async pull(out) {
      for (;;) {
        if (reader === null) {
          if (i >= pieces.length) { out.close(); return; }
          reader = (await next).getReader();
          if (++i < pieces.length) next = body(i);
        }
        const { value, done } = await reader.read();
        if (done) { reader = null; continue; }
        out.enqueue(value);
        return;
      }
    },
  }, { highWaterMark: 0 });
}

function packagedBoot(packaging, pkg, cacheName, reportMemory, total) {
  return async (config, out, { signal } = {}) => {
    signal?.throwIfAborted();
    const digest = workerDigest();
    const abort = new AbortController();
    const loading = signal ? AbortSignal.any([signal, abort.signal]) : abort.signal;
    let loaded = 0, stored = 0, posted = 0;
    const read = carrierReader(packaging, pkg.carriers, cacheName, digest, (bytes, cached) => {
      loaded += bytes;
      if (cached) stored += bytes;
      const now = performance.now();
      if (now - posted > 100 || loaded >= total) {
        posted = now;
        postMessage({ type: 'progress', loaded, total, stored });
      }
    });
    const module = new URL(pkg.module, packaging).href;
    const imageDir = new URL('./', module).href;
    const parts = pkg.fs.parts.map(async (part) => {
      const bytes = new Uint8Array(await new Response(await read(part, loading)).arrayBuffer());
      if (bytes.length !== part.length || hex(new Uint8Array(await digest(bytes))) !== part.sha256)
        throw new Error(`${part.file}: guest files do not match their hash`);
      return bytes;
    });
    for (const part of parts) part.catch(() => {});

    let memory, spareCode;
    if (reportMemory) {
      self.addEventListener('message', ({ data }) => {
        if (data.type === 'sample-guest-memory' && memory)
          postMessage({ type: 'guest-memory', sample: 'after', bytes: memory.buffer.byteLength });
      });
    }
    const onMemory = reportMemory ? (value) => {
      memory = value;
      postMessage({ type: 'guest-memory', sample: 'startup', bytes: memory.buffer.byteLength });
    } : undefined;
    const files = pkg.fs.files.map(([path], i) => ({ path, url: `vfs:${i}` }));
    async function fetchAsset(url, init) {
      url = String(url);
      if (url.startsWith('vfs:')) {
        const [, part, offset, length] = pkg.fs.files[Number(url.slice(4))];
        return new Response((await parts[part]).subarray(offset, offset + length));
      }
      if (url === module) {
        // Compilation and the memory-width probe consume the same download.
        let body;
        if (spareCode) { body = spareCode; spareCode = null; }
        else [body, spareCode] = codeStream(pkg.code.pieces, read, init?.signal).tee();
        return new Response(body, { headers: { 'content-type': 'application/wasm', 'content-length': String(pkg.code.size) } });
      }
      if (url.startsWith(imageDir)) {
        const name = decodeURIComponent(url.slice(imageDir.length));
        if (Object.hasOwn(pkg.chunks, name)) {
          const chunk = pkg.chunks[name];
          return new Response(await read(chunk, init?.signal), { headers: { 'content-length': String(chunk.length) } });
        }
      }
      return fetch(url, init);
    }
    try {
      return await boot({ ...config, module, files: [...files, ...(config.files ?? [])] }, out,
        { fetchAsset, digest, onMemory, signal: loading });
    } finally {
      abort.abort();
    }
  };
}

self.onmessage = async ({ data }) => {
  if (data.type !== 'load-package') return;
  const { packaging, cacheName, reportMemory } = data;
  const pending = [];
  self.onmessage = (event) => pending.push(event);
  try {
    const pkg = await fetchPackaging(packaging);
    const total = Object.values(pkg.carriers).reduce((bytes, c) => bytes + c.size, 0);
    const handle = workerHandler(packagedBoot(packaging, pkg, cacheName, reportMemory, total));
    const receive = (event) => {
      if (event.data.type !== 'digest-result' && event.data.type !== 'sample-guest-memory') handle(event);
    };
    self.onmessage = receive;
    postMessage({ type: 'loader-ready', total });
    for (const event of pending) receive(event);
  } catch (error) {
    self.onmessage = null;
    postMessage({ type: 'error', message: errorText(error) });
  }
};
