// This file is a part of Julia. License is MIT: https://julialang.org/license

export const IMAGE_MANIFEST_SUFFIX = '.data.json';
const MARKER = 'julia.image_data';
const markerName = new TextEncoder().encode(MARKER);
// The splitter writes this small custom section first so the web loader
// can select its verification path without buffering ordinary modules.
const markerPrefix = Uint8Array.of(0, 97, 115, 109, 1, 0, 0, 0,
  0, 1 + markerName.length + 32, markerName.length, ...markerName);
export const IMAGE_PREFIX_SIZE = markerPrefix.length;
export const hasImagePrefix = (bytes) => markerPrefix.every((byte, i) => byte === bytes[i]);
const PAGE = 65536;
const positive = (n) => Number.isSafeInteger(n) && n > 0;
const unsigned = (n) => Number.isSafeInteger(n) && n >= 0;
const hash = (s) => typeof s === 'string' && /^[a-f0-9]{64}$/.test(s);
export const hex = (bytes) => Array.from(bytes, (b) => b.toString(16).padStart(2, '0')).join('');

export function imageManifest(text, name) {
  const fail = (why) => { throw new Error(`image manifest ${name}: ${why}`); };
  let manifest;
  try { manifest = JSON.parse(text); } catch { fail('invalid JSON'); }
  if (manifest?.version !== 2) fail('unsupported format version');
  const { initial_pages, code, chunks, extents } = manifest;
  const bytes = initial_pages * PAGE;
  if (!unsigned(initial_pages) || !unsigned(bytes) ||
      !positive(code?.size) || !hash(code.sha256) ||
      !Array.isArray(chunks) || !Array.isArray(extents)) fail('invalid image layout');
  let length = 0;
  for (const extent of extents) {
    if (!unsigned(extent?.offset) || !unsigned(extent.length) || extent.length > bytes - extent.offset)
      fail('extent exceeds initial memory');
    length += extent.length;
    if (!unsigned(length)) fail('invalid total extent size');
  }
  const names = new Set();
  for (const chunk of chunks) {
    if (!positive(chunk?.size) || !hash(chunk.sha256) ||
        typeof chunk.name !== 'string' || /[/\\:\x00-\x1f]/.test(chunk.name) ||
        !chunk.name.endsWith(`.${chunk.sha256}.bin`) || names.has(chunk.name))
      fail('invalid or duplicate data chunk');
    names.add(chunk.name);
    length -= chunk.size;
    if (length < 0) fail('chunk sizes do not match extents');
  }
  if (length !== 0) fail('chunk sizes do not match extents');
  return manifest;
}

export function manifestIdentityBytes({ version, initial_pages, chunks, extents }) {
  return new TextEncoder().encode(JSON.stringify([version, initial_pages,
    chunks.map(({ name, size, sha256 }) => [name, size, sha256]),
    extents.map(({ offset, length }) => [offset, length])]));
}

export function imageMarker(module) {
  const markers = WebAssembly.Module.customSections(module, MARKER);
  if (!markers.length) return null;
  if (markers.length !== 1 || markers[0].byteLength !== 32)
    throw new Error('invalid split image marker');
  return hex(new Uint8Array(markers[0]));
}

export function checkImageIdentity(marker, identity) {
  if (marker !== identity) throw new Error('image manifest does not match the code module');
}

export class SplitImageSections {
  #remaining = 8;
  #kind = null;
  #size = 0;
  #shift = 0;

  scan(bytes) {
    for (let at = 0; at < bytes.length;) {
      if (this.#remaining) {
        const skip = Math.min(this.#remaining, bytes.length - at);
        this.#remaining -= skip;
        at += skip;
      } else if (this.#kind === null) {
        this.#kind = bytes[at++];
        const section = { 8: 'start', 11: 'data', 12: 'data-count' }[this.#kind];
        if (section) throw new Error(`split image contains a Wasm ${section} section`);
      } else {
        const byte = bytes[at++];
        if (this.#shift === 28 && byte > 15) throw new Error('invalid Wasm section length');
        this.#size += (byte & 127) * 2 ** this.#shift;
        this.#shift += 7;
        if (byte < 128) {
          this.#remaining = this.#size;
          this.#kind = null;
          this.#size = this.#shift = 0;
        }
      }
    }
  }
}

// Chunks partition the concatenation of the original segments, in Wasm
// initialization order. Gaps occupy no file space and overlapping stores
// keep their original order.
export function* imageChunks(manifest, instance) {
  const memory = instance.exports.memory;
  if (!(memory instanceof WebAssembly.Memory) ||
      memory.buffer.byteLength !== manifest.initial_pages * PAGE)
    throw new Error('image manifest does not match the module’s initial memory');
  const buffer = memory.buffer;
  let index = 0, used = 0;
  for (const chunk of manifest.chunks) {
    const views = [];
    let left = chunk.size;
    while (left) {
      const { offset, length } = manifest.extents[index];
      const size = Math.min(left, length - used);
      if (size) views.push(new Uint8Array(buffer, offset + used, size));
      used += size;
      left -= size;
      if (used === length) {
        ++index;
        used = 0;
      }
    }
    yield { chunk, views };
  }
}

export function checkImageSize(name, actual, expected) {
  if (actual !== expected) throw new Error(`${name}: expected ${expected} bytes, got ${actual}`);
}

export function checkImageHash(name, actual, expected) {
  if (actual !== expected) throw new Error(`${name}: SHA-256 mismatch`);
}
