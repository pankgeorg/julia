// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { codeInstaller } from '../../code-install.mjs';

const is64 = process.argv[2] === '64';
const flags = is64 ? 4 : 0;
const index = n => is64 ? BigInt(n) : n;
const section = (kind, body) => [kind, body.length, ...body];
const header = [0, 97, 115, 109, 1, 0, 0, 0];
const constant = is64 ? 0x42 : 0x41;
const moduleBytes = (slot, extraKind = 0, extra = []) => Uint8Array.from([
  ...header,
  ...section(1, [1, 0x60, 0, 0]),
  ...section(2, [2, 3, 106, 105, 116, 1, 48, 1, 0x70, flags, 0, 3, 106, 105, 116, 1, 49, 2, flags, 0]),
  ...section(3, [1, 0]),
  ...(extraKind && extraKind < 9 ? section(extraKind, extra) : []),
  ...section(9, [1, 0, constant, slot, 0x0b, 1, 0]),
  ...section(10, [1, 2, 0, 0x0b]),
  ...(extraKind > 10 ? section(extraKind, extra) : []),
]);

// Export the same wasm32/wasm64 engine handles used by the real guest.
const live = new WebAssembly.Instance(new WebAssembly.Module(Uint8Array.from([
  ...header,
  ...section(4, [1, 0x70, flags, 1]),
  ...section(5, [1, flags, 1]),
  ...section(7, [2, 1, 116, 1, 0, 1, 109, 2, 0]),
]))).exports;
const table = live.t;
const memory = live.m;
let installs = 0;
const install = codeInstaller(() => ({ memory, __indirect_function_table: table }), is64, {
  instantiate(module, imports) { ++installs; return new WebAssembly.Instance(module, imports); },
});
const request = new DataView(memory.buffer, 0, 80);
const before = new Uint8Array(memory.buffer);
const u32 = (offset, value) => request.setUint32(offset, value, true);
const u64 = (offset, value) => request.setBigUint64(offset, BigInt(value), true);
u32(0, 1);
u32(8, is64 ? 64 : 32);
assert.equal(install(index(0), 48, index(100), 16, 0n), 0);
table.grow(index(1));
u32(4, 1);
u32(12, 1);
u64(16, 1);
u32(40, 2);
u32(48, 1);
u32(64, 2);

function check(label, bytes, address = 200, reply = 100, expected = 11) {
  assert.ok(WebAssembly.validate(bytes), `${label}: invalid fixture module`);
  u64(24, address);
  u64(32, bytes.length);
  before.set(bytes, address);
  const snapshot = before.slice();
  assert.equal(install(index(0), 80, index(reply), 16, 0n), expected, label);
  if (expected !== 0) assert.deepEqual(before, snapshot, label);
  assert.equal(table.get(index(0)), null, label);
  assert.equal(typeof table.get(index(1)), expected === 0 ? 'function' : 'object', label);
  if (expected !== 0) assert.equal(table.get(index(1)), null, label);
  console.log(`host shape ${label} status=${expected}`);
}

check('out-of-interval element', moduleBytes(0));
check('start function', moduleBytes(1, 8, [0]));
check('active data', moduleBytes(1, 11, [1, 0, constant, 0, 0x0b, 1, 7]));
check('table definition', moduleBytes(1, 4, [1, 0x70, flags, 0]));
check('memory definition', moduleBytes(1, 5, [1, flags, 0]));
check('table export', moduleBytes(1, 7, [1, 1, 116, 1, 0]));
check('request and reply overlap', moduleBytes(1), 200, 72);
check('module and request overlap', moduleBytes(1), 79);
check('module and reply overlap', moduleBytes(1), 200, 208);
assert.equal(installs, 0);
check('valid install', moduleBytes(1), 200, 100, 0);
assert.equal(installs, 1);
