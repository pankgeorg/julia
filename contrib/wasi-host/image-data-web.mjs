// This file is a part of Julia. License is MIT: https://julialang.org/license

import { IMAGE_MANIFEST_SUFFIX, imageManifest, imageChunks, checkImageSize, checkImageHash, hex } from './image-data.mjs';

const PREFETCH = 4;
const sha256 = async (bytes) => hex(new Uint8Array(await crypto.subtle.digest('SHA-256', bytes)));

async function checkedResponse(response, url) {
  const result = await response;
  if (!result.ok) throw new Error(`${url}: HTTP ${result.status}`);
  return result;
}

export async function fetchImageManifest(url, signal) {
  const path = new URL(url);
  path.pathname += IMAGE_MANIFEST_SUFFIX;
  const response = await fetch(path, { signal });
  if (response.status === 404) return null;
  await checkedResponse(response, path);
  return imageManifest(await response.text(), path);
}

export async function compileImage(response, url, manifest, verify) {
  if (!manifest) return WebAssembly.compileStreaming(response);
  const r = await checkedResponse(response, url);
  const { size, sha256: expected } = manifest.code;
  if (verify) {
    const bytes = await r.arrayBuffer();
    checkImageSize(url, bytes.byteLength, size);
    checkImageHash(url, await sha256(bytes), expected);
    return WebAssembly.compile(bytes);
  }
  let received = 0;
  const body = r.body.pipeThrough(new TransformStream({
    transform(bytes, out) {
      received += bytes.length;
      if (received > size) checkImageSize(url, received, size);
      out.enqueue(bytes);
    },
    flush() { checkImageSize(url, received, size); },
  }));
  return WebAssembly.compileStreaming(new Response(body, {
    headers: { 'Content-Type': r.headers.get('Content-Type') ?? '' },
  }));
}

export function webImageData(manifest, moduleURL, verify, signal) {
  const pending = [];
  let next = 0;
  const prefetch = () => {
    while (pending.length < PREFETCH && next < manifest.chunks.length) {
      const { name } = manifest.chunks[next++];
      const url = new URL(encodeURIComponent(name), moduleURL);
      const response = checkedResponse(fetch(url, { signal }), url);
      response.catch(() => {});
      pending.push(response);
    }
  };
  prefetch();
  return {
    manifest,
    async initialize(instance) {
      for (const { chunk, views } of imageChunks(manifest, instance)) {
        const response = await pending.shift();
        let received = 0, index = 0, used = 0;
        const place = (bytes) => {
          received += bytes.length;
          if (received > chunk.size) checkImageSize(chunk.name, received, chunk.size);
          for (let at = 0; at < bytes.length;) {
            const view = views[index];
            const count = Math.min(view.length - used, bytes.length - at);
            view.set(bytes.subarray(at, at + count), used);
            at += count;
            used += count;
            if (used === view.length) {
              ++index;
              used = 0;
            }
          }
        };
        if (verify) {
          const bytes = new Uint8Array(await response.arrayBuffer());
          checkImageSize(chunk.name, bytes.length, chunk.size);
          checkImageHash(chunk.name, await sha256(bytes), chunk.sha256);
          place(bytes);
        } else {
          try {
            for await (const bytes of response.body) place(bytes);
          } catch (error) {
            throw new Error(`${chunk.name}: could not stream image data (${error.message})`, { cause: error });
          }
          checkImageSize(chunk.name, received, chunk.size);
        }
        prefetch();
      }
    },
  };
}
