// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { readFileSync as read } from 'node:fs';
import { decodeChunk, decodeRecord, encodeRecord, prepareChunk, verifyPair } from '../../pkgimage-format.mjs';
import { binding, encoding, reference, root } from '../../pkgimage-chunk.mjs';
import { emit, hash } from '../../pkgimage-emit.mjs';

const [mode, exe, cache, prefix] = process.argv.slice(2);
const runtimeRecord = read(prefix + '.runtime');
const requestRecord = read(prefix + (mode === 'profile' ? '.wrong' : '.request'));
const input = { exe, cache, runtimeRecord, requestRecord };
const receipt = dir => JSON.parse(read(dir + '/receipt.json'));

if (mode === 'noise') {
  const { chunks, manifestRecord, receipt: actual } = await emit({ ...input, noise: 6000 });
  assert.deepEqual(actual, receipt('first'));
  assert.ok(read('first/manifest.bin').equals(manifestRecord));
  assert.ok(read('first/chunk-0.bin').equals(chunks[0]));
  console.log('identical manifest and chunk after depot move and 6000 extra allocations');
} else if (mode === 'coverage' || mode === 'profile') {
  const { chunks, receipt: actual } = await emit({ ...input, ordinal: 2 });
  assert.equal(chunks.length, 0);
  assert.deepEqual(actual.omissions, [{ ordinal: 2, reason: 'PROFILE' }]);
  console.log(mode, actual.omissions);
} else if (mode === 'symbol') {
  const r = decodeRecord('runtime', runtimeRecord);
  r.symbols.find(s => s.name === 'jl_wasm_stack_check').params.push(0x7f);
  const bad = encodeRecord('runtime', r);
  const k = { ...decodeRecord('request', requestRecord), runtime: hash(bad) };
  const { chunks, receipt: actual } = await emit({ ...input, ordinal: 2,
    runtimeRecord: bad, requestRecord: encodeRecord('request', k) });
  assert.equal(chunks.length, 0);
  assert.deepEqual(actual.omissions, [{ ordinal: 2, reason: 'UNSUPPORTED' }]);
  console.log('incorrect helper type', actual.omissions);
} else if (mode === 'unsupported') {
  const { receipt: actual } = await emit(input);
  const reasons = actual.omissions.map(item => item.reason);
  for (const reason of ['EDGE', 'ROOT', 'UNSUPPORTED']) assert.ok(reasons.includes(reason), reason);
  console.log('caller, foreign wrapper and pointer omissions', actual.omissions);
} else {
  assert.equal(mode, 'verify');
  const first = receipt('first'), second = receipt('second');
  assert.equal(first.expectedRuntime, second.expectedRuntime);
  assert.equal(first.expectedRequest, second.expectedRequest);
  const ji = read(cache);
  const args = { ...first, runtimeRecord, requestRecord, ji, liveProfile: decodeRecord('request', requestRecord).profile,
    manifestRecord: read('first/manifest.bin'), chunks: [read('first/chunk-0.bin')] };
  const { runtime, chunks: [chunk] } = await verifyPair(args);
  assert.equal(first.requests, 0);
  assert.equal(first.emitted, 1);
  assert.equal(chunk.slots, 2);
  assert.ok(chunk.step > 0 && chunk.stepOut > 0);
  assert.deepEqual(chunk.roots, [{ kind: root.CI_FRAME_CELL, ordinal: 2 }]);
  assert.deepEqual(chunk.entries.map(e => [e.ordinal, e.returnAbi, e.invokeApi, e.spec, e.invoke]), [[2, 2, 5, 0, 1]]);
  assert.deepEqual(chunk.fixups.map(f => [f.target, f.encoding, f.index, f.addend]), [
    [reference.ELEMENT_BASE, encoding.SLEB, 0, 0n], [reference.ROOT_CELL, encoding.ULEB, 0, 0n],
  ]);
  assert.equal(chunk.data.bytes.length, 0);
  const names = chunk.imports.filter(i => i.kind === binding.FUNCTION).map(i => runtime.symbols[i.symbol].name);
  assert.deepEqual(names.sort(), ['__multi3', 'ijl_box_int' + runtime.target.pointerBits,
    'ijl_get_pgcstack', 'jl_wasm_safepoint_poll', 'jl_wasm_stack_check']);
  for (const kind of [binding.STACK, binding.TABLE, binding.MEMORY])
    assert.ok(chunk.imports.some(i => i.kind === kind));
  for (const first of [41n, 123456n]) {
    const { module } = prepareChunk(chunk, runtime, { first, dataBase: null, rootCells: [first * 8n],
      symbolValues: runtime.symbols.map((_, i) => BigInt(i + 1)) });
    assert.ok(WebAssembly.validate(module));
  }
  const other = decodeChunk(read('second/chunk-0.bin'));
  assert.equal(other.ji, second.ji.sha256);
  assert.equal(hash(ji), chunk.ji);
  if (other.ji !== chunk.ji) {
    assert.notEqual(other.entries[0].witness, chunk.entries[0].witness);
    await assert.rejects(verifyPair({ ...args, ji: read('second.ji') }));
  }
  console.log('independent builds', first.provider.buildId, second.provider.buildId, first.ji, second.ji);
  console.log('verified', chunk.entries, chunk.imports, chunk.fixups, 'steps', chunk.step, chunk.stepOut);
}
