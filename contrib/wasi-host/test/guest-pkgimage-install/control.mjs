// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { instantiate } from '../../run.mjs';
import { CODE_INSTALL_IO, codeInstaller } from '../../code-install.mjs';
import { reference, root } from '../../pkgimage-chunk.mjs';
import { decodeChunk, decodeRecord, encodeChunk, prepareChunk, sha256 } from '../../pkgimage-format.mjs';

const [path, width] = process.argv.slice(2);
// jl_pi_reason_t (src/wasm-pkgimage-reader.h)
const reason = Object.fromEntries(['OK', 'MAGIC', 'VERSION', 'TYPE', 'FLAGS', 'WIDTH', 'RANGE', 'LIMIT',
  'LENGTH', 'ORDER', 'DUPLICATE', 'RUNTIME', 'REQUEST', 'HASH', 'JI', 'PROVIDER', 'IDENTITY', 'WASM',
  'SIGNATURE', 'UNRESOLVED', 'FIXUP', 'OVERLAP', 'OVERFLOW', 'ROOT', 'UNAVAILABLE', 'BUSY', 'TABLE_FULL',
  'STACK', 'COMPILE', 'INSTANTIATE'].map((name, i) => [name, i]));
const bits = Number(width), word = bits === 64 ? BigInt : Number;
const read = file => readFileSync(new URL('../pkgimage-format/vectors/wasm' + bits + '/' + file, import.meta.url), 'utf8');
const files = Object.fromEntries(read('golden.hex').trim().split('\n').map(line => {
  const [name, hex] = line.split(' ');
  return [name, Buffer.from(hex, 'hex')];
}));
const receipt = JSON.parse(read('vectors.json'));
const runtime = decodeRecord('runtime', files['runtime.bin']);
assert.equal(await sha256(files['runtime.bin']), receipt.R);
const session = instantiate(readFileSync(path), { args: [path], env: {}, preopens: [], processes: false, installCode: false,
  hostExtra: { io(op, p, n, q, m, token) {
    assert.equal(op, CODE_INSTALL_IO);
    return install(p, Number(n), q, Number(m), token);
  } },
});
const x = session.instance.exports;
const table = x.__indirect_function_table;
const view = (p, n) => Buffer.from(x.memory.buffer, Number(p), n);
let installs = 0;
const install = codeInstaller(() => x, bits === 64, {
  instantiate(module, imports) {
    assert.equal(x.busy(), 1);
    assert.equal(x.install(), reason.BUSY);
    new WebAssembly.Instance(module, imports);
    if (++installs === 2) throw new WebAssembly.LinkError('chunk two');
  },
});
try {
  x._initialize();
  Buffer.from(receipt.R + receipt.K + receipt.ji.sha256, 'hex').copy(view(x.pair(), 96));
  const blobs = [files['chunk-0.bin'], files['chunk-1.bin']];
  let truncations = 0;
  for (const [i, blob] of blobs.entries()) {
    assert.equal(await sha256(blob), receipt.chunks[i].sha256);
    blob.copy(view(x.bytes(i), blob.length));
    for (let n = 0; n < blob.length; n++) {
      assert.notEqual(x.prepare(i, n, word(8)), 0);
      truncations++;
    }
    assert.equal(x.prepare(i, blob.length, word((1n << BigInt(bits)) - 1n)), reason.OVERFLOW);
    const section = id => blob.readUInt32LE(128 + 16 * (id - 1) + 4);
    for (const [change, expected] of [
      [b => b[12] = 96 - bits, reason.WIDTH],
      [b => b.writeUInt32LE(0xffffffff, section(4) + 4), reason.FIXUP],
      [b => b.writeUInt32LE(0xffffffff, section(6) + 8), reason.RANGE],
      [b => b.writeBigInt64LE(1n << 62n, section(4) + 16), reason.OVERFLOW],
      [b => b.writeUInt32LE(1, section(2) + 32), reason.SIGNATURE],
      [b => b.writeUInt32LE(0, section(5) + 4), reason.ROOT],
      [b => b.writeUInt32LE(0, section(4) + 24 + 4), reason.OVERLAP],
      [b => b.writeUInt32LE(0xffffffff, 128 + 12), reason.LIMIT],
      [b => b.writeUInt32LE(0xffffffff, section(7)), reason.LIMIT],
    ]) {
      const bad = Buffer.from(blob);
      change(bad);
      bad.copy(view(x.bytes(i), bad.length));
      assert.equal(x.prepare(i, bad.length, word(8)), expected);
    }
    const extended = decodeChunk(blob);
    for (const kind of [root.METHOD_LITERAL, root.EDGE_MI, root.EDGE_FUNCTION]) {
      const index = extended.roots.length;
      extended.roots.push({ kind, ordinal: 1 });
      Object.assign(extended.fixups[2 + index], { target: reference.ROOT_CELL, index, addend: 0n });
    }
    const bytes = Buffer.from(encodeChunk(extended));
    bytes.copy(view(x.bytes(i), bytes.length));
    assert.equal(x.prepare(i, bytes.length, word(8)), reason.OK);
    const ptr = n => BigInt.asUintN(bits, BigInt(n));
    const cells = extended.roots.map((_, j) => ptr(x.cell(i, j)));
    const ref = prepareChunk(extended, runtime, { first: 8n, dataBase: ptr(x.base(i)),
      rootCells: cells, symbolValues: [ptr(x.symbol(0)), ptr(x.symbol(1))] });
    assert.deepEqual(view(x.base(i), ref.data.length), Buffer.from(ref.data));
    assert.throws(() => prepareChunk(extended, runtime, { first: 8n, dataBase: ptr(x.base(i)),
      rootCells: cells.fill(cells[0]), symbolValues: [ptr(x.symbol(0)), ptr(x.symbol(1))] }),
      { code: 'ROOT' });
    const roots = bytes.readUInt32LE(128 + 16 * 4 + 4);
    for (const [offset, value, expected] of [[8, 0, 'ROOT'], [12, 0, 'ROOT'], [16, 2, 'ORDER']]) {
      const bad = Buffer.from(bytes);
      bad.writeUInt32LE(value, roots + offset);
      assert.throws(() => decodeChunk(bad));
      bad.copy(view(x.bytes(i), bad.length));
      assert.equal(x.prepare(i, bad.length, word(8)), reason[expected]);
    }
    blob.copy(view(x.bytes(i), blob.length));
  }
  assert.equal(x.charged(), 0);
  const bases = [];
  for (const attempt of [0, 1, 2]) {
    const start = BigInt(table.length);
    for (const [i, blob] of blobs.entries()) {
      const first = start + BigInt(2 * i);
      const chunk = decodeChunk(blob);
      const high = BigInt('0x' + receipt.placements.find(p => p.chunk === i && p.label === 'high').first);
      for (const slot of [high, first]) {
        assert.equal(x.prepare(i, blob.length, word(slot)), 0);
        const asWord = n => BigInt.asUintN(bits, BigInt(n));
        const ref = prepareChunk(chunk, runtime, { first: slot, dataBase: asWord(x.base(i)),
          rootCells: [asWord(x.cell(i, 0))], symbolValues: [asWord(x.symbol(0)), asWord(x.symbol(1))] });
        assert.deepEqual(view(x.scratch(i), ref.module.length), Buffer.from(ref.module));
        assert.deepEqual(view(x.base(i), ref.data.length), Buffer.from(ref.data));
        assert.deepEqual(view(x.bytes(i), blob.length), blob);
      }
    }
    const result = x.install();
    assert.equal(x.busy(), 0);
    assert.equal(x.charged(), 4 * (attempt + 1));
    assert.equal(x.retired(), 4);
    assert.equal(BigInt(table.length), start + 4n);
    if (!attempt) {
      assert.equal(result, reason.INSTANTIATE);
      for (let i = 0; i < 4; i++) assert.equal(table.get(word(start + BigInt(i))), null);
    } else {
      assert.equal(result, 0);
      bases.push(Number(start));
      for (const base of bases) for (let i = 0; i < 4; i++) {
        const fn = table.get(word(base + i));
        assert.equal(i % 2 ? fn(word(0), word(0), 0, word(0)) : fn(word(0), word(0), word(0)),
          word(i < 2 ? 13 : 26));
      }
    }
  }
  assert.equal(x.exhaust(), 1);
  assert.equal(x.charged(), 65536);
  assert.equal(x.retired(), 65528);
  console.log({ bits, bases, truncations, installs, charged: x.charged(), retired: x.retired(), R: receipt.R, K: receipt.K });
} finally {
  session.dispose();
}
