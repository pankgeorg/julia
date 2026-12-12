// This file is a part of Julia. License is MIT: https://julialang.org/license

import { createHash } from 'node:crypto';
import { manifestIdentityBytes } from '../../image-data.mjs';

const hash = (bytes) => createHash('sha256').update(bytes).digest('hex');
const string = (text) => [Buffer.byteLength(text), ...Buffer.from(text)];
const section = (id, bytes) => [id, bytes.length, ...bytes];

// _start waits on fd_read(0, 16, 1, 8). The image chunk supplies its iovec.
const chunk = Buffer.from([32, 0, 0, 0, 1, 0, 0, 0]);
const chunkHash = hash(chunk);
const chunkName = `image.${chunkHash}.bin`;
const manifest = {
  version: 2, initial_pages: 1,
  chunks: [{ name: chunkName, size: chunk.length, sha256: chunkHash }],
  extents: [{ offset: 16, length: chunk.length }],
};
const identity = Buffer.from(hash(manifestIdentityBytes(manifest)), 'hex');
const code = Buffer.from([
  0, 97, 115, 109, 1, 0, 0, 0,
  ...section(0, [...string('julia.image_data'), ...identity]),
  ...section(1, [2, 0x60, 4, 0x7f, 0x7f, 0x7f, 0x7f, 1, 0x7f, 0x60, 0, 0]),
  ...section(2, [1, ...string('wasi_snapshot_preview1'), ...string('fd_read'), 0, 0]),
  ...section(3, [1, 1]),
  ...section(5, [1, 0, 1]),
  ...section(7, [2, ...string('memory'), 2, 0, ...string('_start'), 0, 1]),
  ...section(10, [1, 13, 0, 0x41, 0, 0x41, 16, 0x41, 1, 0x41, 8, 0x10, 0, 0x1a, 0x0b]),
]);
manifest.code = { size: code.length, sha256: hash(code) };

const file = Buffer.from('packaged file');
const assets = { 'code.wasm': code, [chunkName]: chunk, 'part.wasm': file };
const piece = (file) => ({ file, offset: 0, length: assets[file].length });
const packaging = {
  module: 'guest.wasm',
  code: { size: code.length, pieces: [piece('code.wasm')] },
  chunks: { [chunkName]: piece(chunkName) },
  fs: {
    parts: [{ ...piece('part.wasm'), sha256: hash(file) }],
    files: [['/home/file.txt', 0, 0, file.length]],
  },
  carriers: Object.fromEntries(Object.entries(assets).map(([name, bytes]) =>
    [name, { size: bytes.length, sha256: hash(bytes) }])),
};

export default function handle(req, res, url) {
  res.setHeader('Access-Control-Allow-Origin', '*');
  if (url.pathname === '/h/test/web/packaged-store.html' && url.searchParams.has('relay'))
    res.setHeader('Content-Security-Policy', 'sandbox allow-scripts');
  if (!url.pathname.startsWith('/package/')) return false;
  const name = url.pathname.slice('/package/'.length);
  const json = name === 'packaging.json' ? packaging : name === 'guest.wasm.data.json' ? manifest : null;
  if (json) res.writeHead(200, { 'Content-Type': 'application/json' }).end(JSON.stringify(json));
  else if (Object.hasOwn(assets, name)) res.writeHead(200, { 'Content-Type': 'application/wasm' }).end(assets[name]);
  else res.writeHead(404).end();
  return true;
}
