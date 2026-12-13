// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { codeInstaller } from '../../code-install.mjs';
import { manifestIdentityBytes } from '../../image-data.mjs';
import {
  PackageImageError, decodeChunk, decodeRecord, encodeChunk, encodeRecord, prepareChunk, readJiHeader,
  recordDigest, sha256, verifyDataPair, verifyDependency, verifyPair, verifyPairSync, verifyRuntime,
} from '../../pkgimage-format.mjs';
import { binding, encoding, invoke, reference, returns, root, section } from '../../pkgimage-chunk.mjs';

const args = process.argv.slice(2);
assert.ok(args.length === 0 || (args.length === 2 && args[0] === '--emit'), 'usage: check.mjs [--emit DIR]');
const emit = args[1];
const golden = new URL('./vectors/', import.meta.url);
const expected = new Map();
if (!emit) {
  for (const bits of [32, 64]) {
    const dir = new URL('wasm' + bits + '/', golden);
    for (const line of readFileSync(new URL('golden.hex', dir), 'ascii').trimEnd().split('\n')) {
      const [name, hex] = line.split(' ');
      assert.match(hex, /^(?:[0-9a-f]{2})+$/);
      assert.ok(!expected.has(bits + '/' + name));
      expected.set(bits + '/' + name, Buffer.from(hex, 'hex'));
    }
    expected.set(bits + '/vectors.json', readFileSync(new URL('vectors.json', dir)));
  }
}

const raw = xs => Buffer.from(xs);
const utf8 = s => Buffer.from(s);
const fromHex = s => Buffer.from(s, 'hex');
const cat = (...buffers) => Buffer.concat(buffers);
function number(n, width = 4) {
  const b = Buffer.alloc(width);
  if (width === 8) b.writeBigUInt64LE(BigInt(n));
  else b.writeUIntLE(Number(n), 0, width);
  return b;
}
function leb(value) {
  const bytes = [];
  do {
    const low = value & 127;
    value >>>= 7;
    bytes.push(low | (value ? 128 : 0));
  } while (value);
  return raw(bytes);
}
const paddedZero = bits => raw([...Array(Math.ceil(bits / 7) - 1).fill(128), 0]);
const wasm = raw([0, 97, 115, 109, 1, 0, 0, 0]);
const wasmVec = buffers => cat(leb(buffers.length), ...buffers);
const wasmSection = (id, body) => cat(raw([id]), leb(body.length), body);
const wasmName = name => cat(leb(name.length), utf8(name));
const wasmType = (params, results) => raw([0x60, params.length, ...params, results.length, ...results]);
const wasmBody = code => cat(leb(code.length + 2), raw([0]), code, raw([0x0b]));
const part = (kind, body) => wasmSection(kind, wasmVec(body));

const buildId = (hi, lo) => hi.toString(16).padStart(16, '0') + lo.toString(16).padStart(16, '0');
const idWords = s => [s.slice(0, 16), s.slice(16)].map(x => number(BigInt('0x' + x), 8));
const packageUuid = '22'.repeat(16);
const depUuid = '11'.repeat(16);
const weakUuid = '44'.repeat(16);
const owner = { uuid: packageUuid, name: 'Fixture', buildId: buildId(0xfedcba98n, 0xfedcba9876543210n) };
const companionModule = { uuid: '33'.repeat(16), name: 'FixtureExt', buildId: buildId(0xfedcba98n, 0xdeadbeef76543210n) };
const dep = { uuid: depUuid, name: 'Dependency', buildId: buildId(0xf0f0aa05n, 0x8000000000000001n) };
const core = { uuid: '0'.repeat(32), name: 'Core', buildId: buildId(0x1234567890abcdefn, 0xb000000000000001n) };

const profile = {
  ji: { cacheFlags: 0xa2, coverage: 0, syntax: 1 },
  codeFlags: 0xa2, codegen: ['default-passes', 'no-instrumentation'], preferenceProfile: 'default',
  syntaxEdition: { major: 1, minor: 14 },
};
const jiAbi = { version: 18, os: 'WASI', arch: '', juliaVersion: '1.14.0-beta2', gc: 'fixture-gc',
  branch: 'HEAD', commit: 'd1'.repeat(20) };
const preferences = utf8('fixture-preferences');
const identityDomain = utf8('julia-wasm-ci-v1');

async function witness(bits, ordinal, ji, builtin) {
  const ir = await sha256(utf8('saved IR fixture ' + ordinal));
  const input = cat(identityDomain, fromHex(ji), ...idWords(owner.uuid), ...idWords(owner.buildId),
    number(ordinal), number(ordinal - 1), number(2),
    raw([bits, builtin ? returns.BOXED : returns.REGISTER, builtin ? invoke.ARGS : invoke.SPECSIG]), fromHex(ir));
  assert.equal(input.length, 127);
  return sha256(input);
}

function jiModule(id, provided) {
  const name = utf8(id.name);
  return cat(number(name.length), name, ...idWords(id.uuid), ...idWords(id.buildId).slice(provided ? 1 : 0));
}

function jiBytes(bits, abi, providers, required, flags, heapTag = 0x43) {
  const abiPrefix = cat(fromHex('fb6a6c690d0a1a0a'), number(abi.version, 2), number(0xfeff, 2),
    raw([bits / 8]), ...[abi.os, abi.arch, abi.juliaVersion, abi.gc].map(s => utf8(s + '\0')),
    number(1), utf8(abi.branch + '\0'), utf8(abi.commit + '\0'),
    number(Number(BigInt('0x' + providers[0].buildId.slice(0, 16)))));
  const path = utf8('@depot/packages/Fixture/src/Fixture.jl');
  const depBlock = cat(number(path.length), path, number(27, 8), number(1), number(0, 8),
    number(1), number(0), number(0), number(preferences.length), preferences, number(0, 8));
  const header = cat(raw([flags.cacheFlags, flags.coverage, flags.syntax]),
    ...providers.map(id => jiModule(id, true)), number(0), number(depBlock.length, 8), depBlock,
    ...required.map(id => jiModule(id, false)), number(0), number(0));
  const first = abiPrefix.length + 16 + header.length;
  return cat(abiPrefix, number(first, 8), number(first + 1, 8), header, raw([heapTag]));
}

function template(bits, builtin) {
  const word = bits === 64 ? 0x7e : 0x7f;
  const op = bits === 64 ? 0x42 : 0x41;
  const width = bits === 64 ? 4 : 0;
  const params = [word, word, 0x7f];
  const types = part(1, [wasmType([word], [word]), wasmType([word, word, word], [word]),
    wasmType([...params, word], [word]), wasmType(params, [word])]);
  const imports = part(2, [
    cat(wasmName('jit'), wasmName('0'), raw([1, 0x70, width, 0])),
    cat(wasmName('jit'), wasmName('1'), raw([2, width, 0])),
    cat(wasmName('jit'), wasmName('2'), raw([0, 0])),
  ]);
  const defs = part(3, (builtin ? [3] : [1, 2]).map(leb));
  const initial = cat(raw([op]), paddedZero(bits));
  const globals = part(6, [cat(raw([word, 0]), initial, raw([0x0b]))]);
  const elems = part(9, [cat(raw([0]), initial, raw([0x0b, builtin ? 1 : 2, 1, ...(builtin ? [] : [2])]))]);
  const load = cat(raw([op, 0, bits === 64 ? 0x29 : 0x28, bits === 64 ? 3 : 2]), paddedZero(bits));
  const spec = wasmBody(cat(load, raw([0x10, 0])));
  const code = part(10, [spec, ...(builtin ? [] : [wasmBody(raw([0x20, 0, 0x20, 1, 0x20, 3, 0x10, 1]))])]);
  const dataOffset = wasm.length + types.length + imports.length + defs.length + globals.indexOf(initial) + 1;
  const elementOffset = wasm.length + types.length + imports.length + defs.length + globals.length + elems.indexOf(initial) + 1;
  const rootOffset = wasm.length + types.length + imports.length + defs.length + globals.length + elems.length + code.indexOf(load) + 4;
  return { bytes: cat(wasm, types, imports, defs, globals, elems, code), dataOffset, elementOffset, rootOffset };
}

async function chunkFor(bits, ordinal, runtime, request, ji, builtin = false) {
  const ci = ordinal === 0 ? 13 : 26;
  const { bytes, dataOffset, elementOffset, rootOffset } = template(bits, builtin);
  const word = bits / 8;
  const fixup = (area, encoding, offset, target, index = 0, addend = 0n) =>
    ({ area, encoding, offset, target, index, addend, width: bits });
  return {
    pointerBits: bits, tableBits: bits, runtime, request, ji, ordinal, slots: builtin ? 1 : 2,
    template: bytes, data: { align: word, bytes: Buffer.alloc(6 * word) },
    imports: [
      { kind: binding.TABLE, symbol: null, type: null },
      { kind: binding.MEMORY, symbol: null, type: null },
      { kind: binding.FUNCTION, symbol: 1, type: 0 },
    ],
    fixups: [
      fixup(section.WASM, encoding.SLEB, dataOffset, reference.DATA_ADDRESS, word, -1n),
      fixup(section.WASM, encoding.SLEB, elementOffset, reference.ELEMENT_BASE),
      fixup(section.WASM, encoding.ULEB, rootOffset, reference.ROOT_CELL),
      fixup(section.DATA, encoding.FIXED, 0, reference.ROOT_CELL),
      fixup(section.DATA, encoding.FIXED, word, reference.DATA_ADDRESS, word, 1n),
      fixup(section.DATA, encoding.FIXED, 2 * word, reference.CHUNK_SLOT, builtin ? 0 : 1),
      fixup(section.DATA, encoding.PCREL, 3 * word, reference.DATA_ADDRESS, word),
      fixup(section.DATA, encoding.FIXED, 4 * word, reference.IMPORT_SLOT, 2),
      fixup(section.DATA, encoding.FIXED, 5 * word, reference.STATIC_DATA, 0, BigInt(word)),
    ],
    entries: [{
      ordinal: ci, witness: await witness(bits, ci, ji, builtin),
      returnAbi: builtin ? returns.BOXED : returns.REGISTER,
      invokeApi: builtin ? invoke.ARGS : invoke.SPECSIG, spec: 0, invoke: builtin ? null : 1,
    }],
    roots: [{ kind: root.CI_FRAME_CELL, ordinal: ci }],
    step: 160, stepOut: 64,
  };
}

const blob = async bytes => ({ length: bytes.length, sha256: await sha256(bytes) });
const graph = [
  { uuid: depUuid, name: 'Dependency', kind: 'package', version: '1.0.0', tree: '41'.repeat(20),
    source: 'a1'.repeat(32), deps: [], weakDeps: [weakUuid], extensions: [] },
  { uuid: packageUuid, name: 'Fixture', kind: 'package', version: '2.0.0', tree: '42'.repeat(20),
    source: 'a2'.repeat(32), deps: [depUuid], weakDeps: [], extensions: [] },
  { uuid: weakUuid, name: 'WeakDependency', kind: 'package', version: '1.0.0', tree: '43'.repeat(20),
    source: 'a3'.repeat(32), deps: [], weakDeps: [], extensions: [] },
];
function moduleForRuntime(bits) {
  const limits = bits === 64 ? 4 : 0;
  const word = bits === 64 ? 0x7e : 0x7f;
  const exports = [['memory', 2], ['__indirect_function_table', 1], ['identity', 0]];
  return cat(wasm, part(1, [wasmType([word], [word])]), part(3, [raw([0])]),
    part(4, [raw([0x70, limits, 1])]), part(5, [raw([limits, 1])]),
    part(7, exports.map(([name, kind]) => cat(wasmName(name), raw([kind, 0])))),
    part(10, [wasmBody(raw([0x20, 0]))]));
}

function engineInstall(bits, runtimeCode, chunks, groups) {
  const instance = new WebAssembly.Instance(new WebAssembly.Module(runtimeCode));
  const { memory, __indirect_function_table: table, identity } = instance.exports;
  const word = bits === 64 ? n => BigInt(n) : n => Number(n);
  table.grow(word(1));
  table.set(word(1), identity);
  const install = codeInstaller(() => instance.exports, bits === 64);
  const scratch = new DataView(memory.buffer);
  const set = (offset, value) => scratch.setUint32(offset, value, true);
  const wide = (offset, value) => scratch.setBigUint64(offset, BigInt(value), true);
  set(0, 1);
  set(8, bits);
  assert.equal(install(word(0), 48, word(256), 16, 0n), 0);
  for (const [i, placement] of groups.entries()) {
    const pad = placement.first - BigInt(table.length);
    assert.ok(pad >= 0n);
    table.grow(word(pad));
    const { module, bindings } = placement;
    table.grow(word(chunks[i].slots));
    set(4, 1);
    set(12, chunks[i].slots);
    wide(16, placement.first);
    wide(24, 1024);
    wide(32, module.length);
    set(40, bindings.length);
    bindings.forEach(({ kind, slot }, j) => { set(48 + 16 * j, kind); wide(56 + 16 * j, slot); });
    new Uint8Array(memory.buffer, 1024, module.length).set(module);
    assert.equal(install(word(0), 48 + 16 * bindings.length, word(256), 16, 0n), 0);
    const val = word(placement.root + 1n);
    if (bits === 64) wide(Number(placement.root), val);
    else set(Number(placement.root), val);
    assert.equal(table.get(word(placement.first))(word(0), word(0), word(0)), val);
    assert.equal(table.get(word(placement.first + 1n))(word(0), word(0), 0, word(0)), val);
  }
}

function file(bits, name, bytes) {
  const data = Buffer.from(bytes);
  if (emit) {
    const dir = join(emit, 'wasm' + bits);
    mkdirSync(dir, { recursive: true });
    writeFileSync(join(dir, name), data);
  } else {
    const key = bits + '/' + name;
    assert.deepEqual(data, expected.get(key), key);
    expected.delete(key);
  }
}

const reject = code => error => error instanceof PackageImageError && error.code === code;
const changed = (bytes, mut) => {
  const copy = Buffer.from(bytes);
  mut(copy);
  return copy;
};
const directory = (id, field = 0) => 128 + (id - 1) * 16 + field;

for (const bits of [32, 64]) {
  const word = bits / 8;
  const runtimeCode = moduleForRuntime(bits);
  const systemData = raw([]);
  const r = {
    variant: 'jit', code: await blob(runtimeCode), imageData: await blob(systemData), split: null,
    systemModules: [core], julia: '1eaa2a1bb5a304a54f0d28704fe9af6eadc8cbf9',
    target: { pointerBits: bits, tableBits: bits }, triple: 'wasm' + bits + '-unknown-wasi', cpu: 'generic',
    features: ['simd', 'tail-call'], eh: 'none', sjlj: false,
    layout: '11'.repeat(32), frameAbi: '22'.repeat(32), identityAbi: await sha256(identityDomain),
    jiAbi: { ...jiAbi, arch: 'wasm' + bits },
    symbols: [
      { kind: 'data', name: 'fixture_data', size: 32, align: word },
      { kind: 'function', name: 'fixture_identity', params: [bits === 64 ? 0x7e : 0x7f], results: [bits === 64 ? 0x7e : 0x7f] },
    ],
    libraries: [], installerVersion: 1, formatVersion: 1, symbolMapVersion: 1,
  };
  const runtimeRecord = encodeRecord('runtime', r);
  const R = await recordDigest('runtime', r);
  const k = {
    runtime: R, package: packageUuid, graph, profile, workload: '21'.repeat(32),
    compiler: '31'.repeat(32), llvm: '41'.repeat(32), recipe: '51'.repeat(32),
  };
  const requestRecord = encodeRecord('request', k);
  const K = await recordDigest('request', k);
  const ji = jiBytes(bits, r.jiAbi, [owner], [dep, core], profile.ji);
  const snapshot = readJiHeader(ji, r);
  assert.ok(BigInt('0x' + snapshot.providers[0].buildId) > BigInt(Number.MAX_SAFE_INTEGER));
  assert.ok(BigInt('0x' + snapshot.required[1].buildId.slice(0, 16)) > BigInt(Number.MAX_SAFE_INTEGER));
  assert.deepEqual(snapshot.providers, [owner]);
  const multi = jiBytes(bits, r.jiAbi, [owner, companionModule], [dep, core], profile.ji);
  assert.deepEqual(readJiHeader(multi, r).providers, [owner, companionModule]);
  assert.deepEqual(snapshot.required, [dep, core]);
  const depJi = jiBytes(bits, r.jiAbi, [dep], [core], profile.ji);
  const prefSha = await sha256(preferences);
  const systemDep = { id: core, cache: null };
  const depRequest = { ...k, package: depUuid, graph: [graph[0], graph[2]] };
  const depRequestRecord = encodeRecord('request', depRequest);
  const depManifest = {
    runtime: R, request: await sha256(depRequestRecord),
    target: r.target, profile, providers: [dep], required: [systemDep], preferences: prefSha,
    ji: await blob(depJi), chunks: [], omissions: [{ ordinal: 17, reason: 'NO_IR' }],
  };
  const depRecord = encodeRecord('manifest', depManifest);
  const jiRef = await blob(ji);
  const inputs = await Promise.all([0, 1].map(i => chunkFor(bits, i, R, K, jiRef.sha256)));
  const chunks = inputs.map(encodeChunk);
  const argsChunk = encodeChunk(await chunkFor(bits, 0, R, K, jiRef.sha256, true));
  assert.equal(decodeChunk(argsChunk).entries[0].invoke, null);
  assert.deepEqual(encodeChunk(decodeChunk(argsChunk)), argsChunk);
  const m = {
    runtime: R, request: K, target: r.target, profile, providers: [owner],
    required: [{ id: dep, cache: { manifest: await sha256(depRecord), ji: depManifest.ji } }, systemDep],
    preferences: prefSha, ji: jiRef, chunks: await Promise.all(chunks.map(blob)),
    omissions: [{ ordinal: 42, reason: 'ROOT' }],
  };
  const manifestRecord = encodeRecord('manifest', m);
  const expectedManifest = await sha256(manifestRecord);
  const pair = { runtimeRecord, requestRecord, manifestRecord, expectedManifest, expectedRuntime: R,
    expectedRequest: K, liveProfile: profile, ji, chunks };

  assert.equal(new Set([R, K, expectedManifest, m.ji.sha256, ...m.chunks.map(c => c.sha256)]).size, 6);
  for (const [kind, bytes] of [['runtime', runtimeRecord], ['request', requestRecord], ['manifest', manifestRecord]]) {
    assert.deepEqual(encodeRecord(kind, decodeRecord(kind, bytes)), bytes);
    assert.throws(() => decodeRecord(kind, bytes.subarray(0, -1)), reject('LENGTH'));
    assert.throws(() => decodeRecord(kind, changed(bytes, b => { b[11] = 1; })), reject('FLAGS'));
    assert.throws(() => decodeRecord(kind, changed(bytes, b => { b[16] = 99; })), reject('TYPE'));
  }
  assert.deepEqual(encodeRecord('request', Object.fromEntries(Object.entries(k).reverse())), requestRecord);
  assert.throws(() => encodeRecord('request', { ...k, graph: [...graph].reverse() }), reject('ORDER'));
  assert.throws(() => encodeRecord('request', { ...k, unsupportedField: 0 }), reject('SCHEMA'));
  assert.throws(() => readJiHeader(ji, { ...r, jiAbi: { ...r.jiAbi, branch: 'other' } }), reject('JI'));
  for (const bytes of chunks) {
    const chunk = decodeChunk(bytes);
    assert.deepEqual(encodeChunk(chunk), bytes);
    for (let n = 0; n < bytes.length; ++n)
      assert.throws(() => decodeChunk(bytes.subarray(0, n)), reject('LENGTH'));
  }

  assert.deepEqual(await verifyRuntime({ record: runtimeRecord, expectedRuntime: R, code: runtimeCode,
    imageData: systemData }), r);
  const splitBytes = utf8('split-data');
  const splitRef = await blob(splitBytes);
  const splitName = 'runtime.data.0.' + splitRef.sha256 + '.bin';
  const layout = await sha256(manifestIdentityBytes({ version: 2, initial_pages: 1,
    chunks: [{ name: splitName, size: splitRef.length, sha256: splitRef.sha256 }],
    extents: [{ offset: 1024, length: splitRef.length }],
  }));
  const splitCode = cat(wasm, wasmSection(0, cat(wasmName('julia.image_data'), fromHex(layout))),
    runtimeCode.subarray(wasm.length));
  const splitR = { ...r, code: await blob(splitCode), imageData: splitRef,
    split: { layout, chunks: [{ ...splitRef, name: splitName }] } };
  const splitRecord = encodeRecord('runtime', splitR);
  const splitPair = { record: splitRecord, expectedRuntime: await sha256(splitRecord), code: splitCode, imageData: splitBytes };
  assert.notEqual(splitPair.expectedRuntime, R);
  assert.deepEqual(await verifyRuntime(splitPair), splitR);
  await assert.rejects(verifyRuntime({ ...splitPair, imageData: changed(splitBytes, b => { b[0] = 0; }) }), reject('HASH'));
  const wrongSplit = encodeRecord('runtime', { ...splitR, split: { ...splitR.split, layout: 'f0'.repeat(32) } });
  await assert.rejects(verifyRuntime({ ...splitPair, record: wrongSplit, expectedRuntime: await sha256(wrongSplit) }),
    reject('RUNTIME'));
  const malformed = raw([0]);
  await assert.rejects(verifyRuntime({ ...splitPair, record: malformed }), reject('RUNTIME'));
  for (const [field, code] of [['runtimeRecord', 'RUNTIME'], ['requestRecord', 'REQUEST'], ['manifestRecord', 'HASH']])
    await assert.rejects(verifyPair({ ...pair, [field]: malformed }), reject(code));
  const data = await verifyDataPair(pair);
  await assert.rejects(verifyDependency(data, 0, malformed, depRequestRecord), reject('DEPENDENCY'));
  await assert.rejects(verifyDependency(data, 0, depRecord, malformed), reject('DEPENDENCY'));
  const loaded = await verifyPair(pair);
  const hash = bytes => createHash('sha256').update(bytes).digest('hex');
  assert.deepEqual(verifyPairSync(pair, hash), loaded);
  assert.throws(() => verifyPairSync({ ...pair, requestRecord: malformed }, hash), reject('REQUEST'));
  assert.deepEqual(await verifyDependency(data, 0, depRecord, depRequestRecord), depManifest);
  assert.deepEqual((await verifyDataPair({
    ...pair, requestRecord: depRequestRecord, expectedRequest: depManifest.request,
    manifestRecord: depRecord, expectedManifest: await sha256(depRecord), ji: depJi,
  })).manifest, depManifest);

  const high = bits === 64 ? 0x9000000000000000n : 0x90000000n;
  const placements = [];
  const installed = { low: [], second: [] };
  for (const [j, chunk] of loaded.chunks.entries()) {
    for (const [label, first, dataBase, cell] of [
      ['low', 8n + BigInt(j) * 5n, 4096n + 64n * BigInt(j), 8192n + 64n * BigInt(j)],
      ['second', 64n + BigInt(j) * 5n, 16384n + 64n * BigInt(j), 32768n + 64n * BigInt(j)],
      ['high', high + 8n + BigInt(j) * 5n, high + 4096n, high + 8192n],
    ]) {
      const staticData = 51200n;
      const prepared = prepareChunk(chunk, r, { first, dataBase, rootCells: [cell], symbolValues: [staticData, 1n] });
      const { module, data, bindings } = prepared;
      assert.ok(WebAssembly.validate(module));
      assert.deepEqual(data, new Uint8Array(cat(number(cell, word), number(dataBase + BigInt(word + 1), word),
        number(first + BigInt(chunk.slots - 1), word), number(word === 8 ? 0xfffffffffffffff0n : 0xfffffff8, word),
        number(1, word), number(staticData + BigInt(word), word))));
      assert.deepEqual(bindings.map(b => b.slot), [0n, 0n, 1n]);
      installed[label]?.push({ ...prepared, first, root: cell });
      const stem = 'chunk-' + j + '-' + label;
      file(bits, stem + '.wasm', module);
      file(bits, stem + '-data.bin', data);
      const hex = n => n.toString(16).padStart(word * 2, '0');
      placements.push({ chunk: j, label, first: hex(first), dataBase: hex(dataBase),
        rootCells: [hex(cell)], symbolValues: [hex(staticData), hex(1n)], module: stem + '.wasm', data: stem + '-data.bin' });
    }
  }
  for (const group of Object.values(installed)) engineInstall(bits, runtimeCode, loaded.chunks, group);

  const replaceManifest = async (replacement, extra = {}) => {
    const bytes = encodeRecord('manifest', replacement);
    return verifyPair({ ...pair, manifestRecord: bytes, expectedManifest: await sha256(bytes), ...extra });
  };
  await assert.rejects(replaceManifest({ ...m, runtime: 'f0'.repeat(32) }), reject('RUNTIME'));
  await assert.rejects(replaceManifest({ ...m, request: 'f1'.repeat(32) }), reject('REQUEST'));
  await assert.rejects(replaceManifest({ ...m, required: [...m.required].reverse() }), reject('DEPENDENCY'));
  await assert.rejects(replaceManifest({ ...m, providers: [companionModule, owner] }), reject('JI'));
  await assert.rejects(replaceManifest({ ...m, providers: [{ ...owner, buildId: dep.buildId }] }), reject('PROVIDER'));
  await assert.rejects(verifyPair({ ...pair, liveProfile: { ...profile, codeFlags: profile.codeFlags ^ 64 } }), reject('FLAGS'));
  await assert.rejects(verifyPair({ ...pair, liveProfile: { ...profile, syntaxEdition: { major: 1, minor: 15 } } }),
    reject('FLAGS'));
  await assert.rejects(replaceManifest({ ...m, ji: { ...jiRef, length: ji.length + 1 } }), reject('LENGTH'));
  await assert.rejects(verifyPair({ ...pair, chunks: [...chunks].reverse() }), reject('HASH'));
  await assert.rejects(verifyPair({ ...pair, ji: changed(ji, b => { b[b.length - 1] ^= 1; }) }), reject('HASH'));
  await assert.rejects(verifyDependency(data, 0, encodeRecord('manifest', { ...depManifest, runtime: 'ff'.repeat(32) }),
    depRequestRecord),
    reject('DEPENDENCY'));
  await assert.rejects(verifyDependency(data, 0, depRecord, requestRecord), reject('DEPENDENCY'));

  const newer = jiBytes(bits, r.jiAbi, [owner], [dep, core], profile.ji, 0x44);
  const newerRef = await blob(newer);
  const newerChunks = await Promise.all([0, 1].map(async i =>
    encodeChunk(await chunkFor(bits, i, R, K, newerRef.sha256))));
  const newerManifest = { ...m, ji: newerRef, chunks: await Promise.all(newerChunks.map(blob)) };
  assert.notEqual(await recordDigest('manifest', newerManifest), expectedManifest);
  assert.equal((await replaceManifest(newerManifest, { ji: newer, chunks: newerChunks })).manifest.request, K);
  await assert.rejects(replaceManifest({ ...m, ji: newerRef }, { ji: newer }), reject('JI'));
  const mixed = encodeChunk({ ...inputs[0], runtime: '55'.repeat(32) });
  await assert.rejects(replaceManifest({ ...m, chunks: [await blob(mixed), m.chunks[1]] },
    { chunks: [mixed, chunks[1]] }), reject('RUNTIME'));

  const rejections = {};
  const rejectionPair = async (label, runtime, request, code) => {
    const badRuntimeRecord = encodeRecord('runtime', runtime);
    const R = await sha256(badRuntimeRecord);
    const badRequestRecord = encodeRecord('request', { ...request, runtime: R });
    const K = await sha256(badRequestRecord);
    const badChunks = inputs.map(chunk => encodeChunk({ ...chunk, runtime: R, request: K }));
    const badManifestRecord = encodeRecord('manifest', { ...m, runtime: R, request: K,
      chunks: await Promise.all(badChunks.map(blob)) });
    const manifest = await sha256(badManifestRecord);
    const runtimeFile = R === pair.expectedRuntime ? 'runtime.bin' : label + '-runtime.bin';
    const requestFile = label + '-request.bin', manifestFile = label + '-manifest.bin';
    const chunkFiles = badChunks.map((_, i) => label + '-chunk-' + i + '.bin');
    if (R !== pair.expectedRuntime) file(bits, runtimeFile, badRuntimeRecord);
    file(bits, requestFile, badRequestRecord);
    file(bits, manifestFile, badManifestRecord);
    badChunks.forEach((bytes, i) => file(bits, chunkFiles[i], bytes));
    rejections[label] = { code, R, K, manifest, runtimeFile, requestFile, manifestFile, chunkFiles };
    const badPair = { ...pair, runtimeRecord: badRuntimeRecord, expectedRuntime: R,
      requestRecord: badRequestRecord, expectedRequest: K, manifestRecord: badManifestRecord,
      expectedManifest: manifest, chunks: badChunks };
    await assert.rejects(verifyPair(badPair), reject(code));
    return badPair;
  };
  const unknownIdentity = await rejectionPair('unknown-identity', { ...r, identityAbi: '00'.repeat(32) }, k, 'IDENTITY');
  assert.deepEqual((await verifyDataPair(unknownIdentity)).manifest.ji, jiRef);
  await rejectionPair('missing-dependency', r, { ...k, graph: [{ ...graph[1], deps: [] }] }, 'DEPENDENCY');

  async function childWith(request, change = {}) {
    const requestRecord = encodeRecord('request', request);
    const manifestRecord = encodeRecord('manifest', { ...depManifest, ...change, request: await sha256(requestRecord) });
    const required = [{ ...m.required[0], cache: { ...m.required[0].cache, manifest: await sha256(manifestRecord) } },
      systemDep];
    return { requestRecord, manifestRecord, parentRecord: encodeRecord('manifest', { ...m, required }) };
  }
  const wrongTree = await childWith({ ...depRequest, graph: [{ ...graph[0], tree: 'aa'.repeat(20) }, graph[2]] });
  const wrongTreeHash = await sha256(wrongTree.parentRecord);
  const wrongTreeParent = await verifyDataPair({ ...pair, manifestRecord: wrongTree.parentRecord, expectedManifest: wrongTreeHash });
  await assert.rejects(verifyDependency(wrongTreeParent, 0, wrongTree.manifestRecord, wrongTree.requestRecord),
    reject('DEPENDENCY'));
  file(bits, 'wrong-tree-request.bin', wrongTree.requestRecord);
  file(bits, 'wrong-tree-dependency.bin', wrongTree.manifestRecord);
  file(bits, 'wrong-tree-manifest.bin', wrongTree.parentRecord);
  rejections['wrong-tree'] = { code: 'DEPENDENCY', manifest: wrongTreeHash, manifestFile: 'wrong-tree-manifest.bin',
    dependencyManifestFile: 'wrong-tree-dependency.bin', dependencyRequestFile: 'wrong-tree-request.bin', requiredIndex: 0 };

  for (const mismatch of [
    await childWith(depRequest, { providers: [{ ...dep, buildId: owner.buildId }] }),
    await childWith(depRequest, { providers: [{ ...dep, name: 'Other' }, dep] }),
    await childWith({ ...depRequest, graph: [graph[0]] }),
  ]) {
    const parent = await verifyDataPair({
      ...pair, manifestRecord: mismatch.parentRecord, expectedManifest: await sha256(mismatch.parentRecord),
    });
    await assert.rejects(verifyDependency(parent, 0, mismatch.manifestRecord, mismatch.requestRecord),
      reject('DEPENDENCY'));
  }

  const badOrder = encodeChunk({ ...inputs[0], ordinal: 1 });
  await assert.rejects(replaceManifest({ ...m, chunks: [await blob(badOrder), m.chunks[1]] },
    { chunks: [badOrder, chunks[1]] }), reject('ORDER'));
  const fix = Buffer.from(chunks[0]).readUInt32LE(directory(section.FIXUPS, 4));
  const corruptions = [
    ['VERSION', b => b.writeUInt16LE(2, 8)],
    ['WIDTH', b => b.writeUInt8(16, 12)],
    ['FLAGS', b => b.writeUInt32LE(1, 28)],
    ['FLAGS', b => b.writeUInt16LE(1, directory(section.IMPORTS, 2))],
    ['LENGTH', b => b.writeUInt32LE(b.length + 1, 16)],
    ['LIMIT', b => b.writeUInt32LE(0xffffffff, directory(section.ROOTS, 12))],
    ['LENGTH', b => b.writeUInt32LE(241, directory(section.WASM, 4))],
    ['DUPLICATE', b => b.writeUInt16LE(section.WASM, directory(section.IMPORTS))],
    ['TYPE', b => b.writeUInt16LE(38, directory(section.IMPORTS))],
    ['TYPE', b => b.writeUInt8(99, fix + 2)],
    ['TYPE', b => b.writeUInt32LE(99, fix + 8)],
    ['FIXUP', b => b.writeUInt32LE(0xfffffffc, fix + 4)],
    ['OVERLAP', b => b.writeUInt32LE(b.readUInt32LE(fix + 4), fix + 24 + 4)],
    ['OVERFLOW', b => b.writeBigInt64LE(0x7fffffffffffffffn, fix + 16)],
  ];
  for (const [code, mutate] of corruptions)
    assert.throws(() => decodeChunk(changed(chunks[0], mutate)), reject(code), code);

  const place = { first: 8n, dataBase: 4096n, rootCells: [8192n], symbolValues: [51200n, 1n] };
  const max = (1n << BigInt(bits)) - 1n;
  const badRuntime = { ...r, symbols: [r.symbols[0], { ...r.symbols[1], params: [] }] };
  assert.throws(() => prepareChunk(loaded.chunks[0], badRuntime, place), reject('SIGNATURE'));
  assert.throws(() => prepareChunk(loaded.chunks[0], r, { ...place, first: max }), reject('OVERFLOW'));
  assert.throws(() => prepareChunk(loaded.chunks[0], r, { ...place, dataBase: max + 1n - BigInt(word) }), reject('OVERFLOW'));
  assert.throws(() => prepareChunk(loaded.chunks[0], r, { ...place, rootCells: [max + 1n] }), reject('OVERFLOW'));
  assert.throws(() => prepareChunk(loaded.chunks[0], r, { ...place, rootCells: [place.dataBase] }), reject('ROOT'));
  assert.throws(() => encodeChunk({ ...inputs[0], data: { ...inputs[0].data, align: 3 } }), reject('RANGE'));

  file(bits, 'runtime.bin', runtimeRecord);
  file(bits, 'request.bin', requestRecord);
  file(bits, 'manifest.bin', manifestRecord);
  file(bits, 'dependency.bin', depRecord);
  file(bits, 'dependency-request.bin', depRequestRecord);
  file(bits, 'boot.wasm', runtimeCode);
  file(bits, 'package-ji.bin', ji);
  file(bits, 'dependency-ji.bin', depJi);
  file(bits, 'chunk-args.bin', argsChunk);
  chunks.forEach((bytes, i) => file(bits, 'chunk-' + i + '.bin', bytes));
  file(bits, 'vectors.json', utf8(JSON.stringify({
    R, K, manifest: expectedManifest, ji: m.ji, chunks: m.chunks, providers: m.providers,
    required: m.required, liveProfile: profile, placements, rejections,
  }, null, 2) + '\n'));
  console.log('wasm%d: 2 chunks (%s bytes), %d truncations, two base ranges, io(41) installs; R=%s K=%s manifest=%s',
    bits, chunks.map(b => b.length).join(', '), chunks.reduce((n, b) => n + b.length, 0), R, K, expectedManifest);
}
assert.equal(expected.size, 0, 'unexercised golden files');
