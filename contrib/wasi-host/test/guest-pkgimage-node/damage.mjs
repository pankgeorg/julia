// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { readFileSync as read, writeFileSync as write } from 'node:fs';
import { decodeRecord, encodeRecord } from '../../pkgimage-format.mjs';
import { hash } from '../../pkgimage-emit.mjs';
import { localPackageImages } from '../../pkgimage-node.mjs';

const [mode, cache, original, exe] = process.argv.slice(2);
const dir = cache + '.wasm/';
const file = dir + 'receipt.json';
const receipt = JSON.parse(read(file));
let pin = original;
let reason;
function flip(path) {
  const data = read(path);
  data[data.length - 1] ^= 1;
  write(path, data);
}
if (mode === 'receipt') {
  write(file, 'invalid JSON');
  reason = /untrusted receipt/;
} else if (mode === 'request') {
  write(dir + 'request.bin', 'invalid request');
  reason = /request hash mismatch/;
} else if (mode === 'companion') {
  flip(dir + 'chunk-0.bin');
  reason = /companion hash mismatch/;
} else if (mode === 'corrupt-data' || mode === 'independent') {
  if (mode === 'corrupt-data') flip(cache);
  reason = /\.ji (hash|length) mismatch/;
} else {
  const runtime = mode === 'runtime';
  assert.ok(runtime || mode === 'preferences');
  const kind = runtime ? 'runtime' : 'manifest';
  const path = dir + kind + '.bin';
  const record = decodeRecord(kind, read(path));
  if (runtime) record.code.sha256 = '0'.repeat(64);
  else record.preferences = hash(Buffer.from('different'));
  const bytes = encodeRecord(kind, record);
  write(path, bytes);
  receipt[runtime ? 'expectedRuntime' : 'expectedManifest'] = hash(bytes);
  write(file, JSON.stringify(receipt));
  pin = hash(read(file));
  reason = runtime ? /wrong boot module/ : /preferences hash mismatch/;
}
const admit = localPackageImages(read(exe + '.wasm'));
assert.throws(() => admit(pin + ':' + cache), reason);
console.error(mode, String(reason));
console.log(pin);
