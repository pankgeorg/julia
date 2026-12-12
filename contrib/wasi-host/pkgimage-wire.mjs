// This file is a part of Julia. License is MIT: https://julialang.org/license

export class PackageImageError extends Error {
  constructor(code, message) {
    super(message);
    this.name = 'PackageImageError';
    this.code = code;
  }
}

export function requireImage(ok, code, message) {
  if (!ok) throw new PackageImageError(code, message);
}

export const MiB = 1024 * 1024;
export const limits = Object.freeze({
  metadata: MiB,
  ji: 64 * MiB,
  jiHeader: 16 * MiB,
  jiFiles: 65536,
  wasm: MiB,
  data: MiB,
  chunk: 4 * MiB,
  chunks: 256,
  group: 64 * MiB,
  slots: 65536,
  imports: 4096,
  relocations: 65536,
  roots: 4096,
  entries: 4096,
  ordinals: 65536,
  step: MiB,
  string: 1024,
  list: 8192,
  depth: 16,
});

export const absent = 0xffffffff;
export const u32max = 0xffffffff;
const encoder = new TextEncoder();
const decoder = new TextDecoder('utf-8', { fatal: true, ignoreBOM: true });

export function utf8(s) {
  requireImage(typeof s === 'string' && !/[\uD800-\uDFFF]/u.test(s), 'SCHEMA', 'invalid string');
  return encoder.encode(s);
}

export function string(bytes) {
  try {
    return decoder.decode(bytes);
  } catch {
    throw new PackageImageError('SCHEMA', 'invalid UTF-8');
  }
}

export function bytesOf(value) {
  requireImage(value instanceof Uint8Array, 'SCHEMA', 'expected Uint8Array');
  return value;
}

export function hex(bytes) {
  return Array.from(bytes, b => b.toString(16).padStart(2, '0')).join('');
}

export function fixedHex(value, size) {
  requireImage(typeof value === 'string' && value.length === size * 2 && !/[^0-9a-f]/.test(value),
    'SCHEMA', 'invalid fixed-width lowercase hex');
  return value;
}

export function unhex(value, size) {
  fixedHex(value, size);
  const bytes = new Uint8Array(size);
  for (let i = 0; i < size; ++i) bytes[i] = Number.parseInt(value.slice(2 * i, 2 * i + 2), 16);
  return bytes;
}

export function uint(value, max = u32max, min = 0) {
  requireImage(Number.isInteger(value) && value >= min && value <= max, 'RANGE', 'unsigned integer out of range');
  return value;
}

export function oneOf(value, values) {
  requireImage(values.includes(value), 'TYPE', 'unknown or unsupported discriminator');
  return value;
}

export function alignment(value) {
  uint(value, 65536, 1);
  requireImage((value & (value - 1)) === 0, 'RANGE', 'alignment must be a power of two');
  return value;
}

export async function sha256(bytes) {
  return hex(new Uint8Array(await globalThis.crypto.subtle.digest('SHA-256', bytesOf(bytes))));
}

export function equalBytes(a, b) {
  return a.length === b.length && a.every((byte, i) => byte === b[i]);
}

export class Reader {
  constructor(bytes) {
    this.bytes = bytesOf(bytes);
    this.view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    this.pos = 0;
  }

  get left() { return this.bytes.length - this.pos; }

  take(n) {
    requireImage(Number.isSafeInteger(n) && n >= 0 && n <= this.left, 'LENGTH', 'truncated or invalid field length');
    const start = this.pos;
    this.pos += n;
    return this.bytes.subarray(start, this.pos);
  }

  u8() { return this.take(1)[0]; }
  u16() { this.take(2); return this.view.getUint16(this.pos - 2, true); }
  u32() { this.take(4); return this.view.getUint32(this.pos - 4, true); }
  u64() { this.take(8); return this.view.getBigUint64(this.pos - 8, true); }
  i64() { this.take(8); return this.view.getBigInt64(this.pos - 8, true); }

  finish() {
    requireImage(this.left === 0, 'LENGTH', 'unexpected trailing bytes');
  }

  expect(bytes, code = 'MAGIC') {
    requireImage(equalBytes(this.take(bytes.length), bytes), code, 'unexpected bytes');
  }
}

export class Writer {
  constructor(size) {
    this.bytes = new Uint8Array(size);
    this.view = new DataView(this.bytes.buffer);
    this.pos = 0;
  }

  raw(bytes) { this.bytes.set(bytes, this.pos); this.pos += bytes.length; }
  u8(n) { this.view.setUint8(this.pos, n); this.pos += 1; }
  u16(n) { this.view.setUint16(this.pos, n, true); this.pos += 2; }
  u32(n) { this.view.setUint32(this.pos, n, true); this.pos += 4; }
  i64(n) { this.view.setBigInt64(this.pos, n, true); this.pos += 8; }

  finish() {
    requireImage(this.pos === this.bytes.length, 'LENGTH', 'incorrect encoded size');
    return this.bytes;
  }
}
