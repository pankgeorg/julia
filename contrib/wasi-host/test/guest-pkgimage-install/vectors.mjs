// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { readFileSync, writeFileSync } from 'node:fs';
import { encodeRecord, encodeChunk, verifyRuntime, verifyPair, readJiHeader } from '../../pkgimage-format.mjs';
import { binding, encoding, reference, section } from '../../pkgimage-chunk.mjs';

const [exe, layout, cache] = process.argv.slice(2);
const digest = data => createHash('sha256').update(data).digest('hex');
const blob = bytes => ({ length: bytes.length, sha256: digest(bytes) });
const ji = readFileSync(cache);
const code = readFileSync(exe + '.wasm');
const keys = [...readFileSync('keys', 'utf8').matchAll(/^key ([fg]) (\d+) (\d+) ([0-9a-f]{64})$/gm)];
assert.equal(keys.length, 2);
assert.equal(keys[0][3], keys[1][3]);

function activeData(bytes) {
  let pos = 8;
  function index() {
    let n = 0, scale = 1;
    while (true) {
      const b = bytes[pos++];
      n += (b & 127) * scale;
      if (b < 128) return n;
      scale *= 128;
      assert.ok(scale < 2 ** 70);
    }
  }
  while (pos < bytes.length) {
    const kind = bytes[pos++], size = index();
    if (kind !== 11) { pos += size; continue; }
    const end = pos + size, n = index(), parts = [];
    for (let i = 0; i < n; i++) {
      assert.equal(index(), 0);
      assert.equal(bytes[pos++], 0x42);
      index();
      assert.equal(bytes[pos++], 0x0b);
      const length = index();
      parts.push(bytes.subarray(pos, pos + length));
      pos += length;
    }
    assert.equal(pos, end);
    return Buffer.concat(parts);
  }
  assert.fail('missing data section');
}

const imageData = activeData(code);
const target = { pointerBits: 64, tableBits: 64 };
let pos = 13;
function cstring() {
  const end = ji.indexOf(0, pos);
  assert.ok(end >= pos);
  const str = ji.toString('utf8', pos, end);
  pos = end + 1;
  return str;
}
const jiAbi = { version: ji.readUInt16LE(8), os: cstring(), arch: cstring(), juliaVersion: cstring(), gc: cstring() };
pos += 4;
Object.assign(jiAbi, { branch: cstring(), commit: cstring() });
const header = readJiHeader(ji, { target, jiAbi });
const provider = header.providers[0];
assert.equal(provider.name, 'PIProbe');
const runtime = {
  variant: 'jit', target, code: blob(code), imageData: blob(imageData), split: null,
  systemModules: [...header.required].sort((a, b) => Buffer.compare(Buffer.from(a.uuid + a.name), Buffer.from(b.uuid + b.name))),
  julia: '1eaa2a1bb5a304a54f0d28704fe9af6eadc8cbf9', jiAbi,
  triple: 'wasm64-unknown-wasi', cpu: 'generic', features: ['exception-handling', 'tail-call'],
  eh: 'exnref', sjlj: true, layout: digest(readFileSync(layout)),
  frameAbi: digest(readFileSync(new URL('../../../../src/wasm-frames.cpp', import.meta.url))),
  identityAbi: digest('julia-wasm-ci-v1'),
  symbols: [{ kind: 'function', name: 'ijl_box_int64', params: [126], results: [126] },
    { kind: 'function', name: 'ijl_get_pgcstack', params: [], results: [126] }],
  libraries: [], installerVersion: 1, formatVersion: 1, symbolMapVersion: 1,
};
const runtimeRecord = encodeRecord('runtime', runtime);
const R = digest(runtimeRecord);
await verifyRuntime({ record: runtimeRecord, expectedRuntime: R, code, imageData });
const profile = { ji: header.flags, codeFlags: Number(keys[0][3]), codegen: ['fixture', 'no-instrumentation'],
  preferenceProfile: 'default', syntaxEdition: { major: 1, minor: header.flags.syntax + 13 } };
const source = readFileSync('sources/PIProbe/src/PIProbe.jl');
const project = readFileSync('sources/PIProbe/Project.toml');
function gitId(kind, bytes) {
  return createHash('sha1').update(kind + ' ' + bytes.length + '\0').update(bytes).digest();
}
const tree = entries => gitId('tree', Buffer.concat(entries.flatMap(([mode, name, sha]) =>
  [Buffer.from(mode + ' ' + name + '\0'), sha])));
const src = tree([['100644', 'PIProbe.jl', gitId('blob', source)]]);
const id = tree([['100644', 'Project.toml', gitId('blob', project)], ['40000', 'src', src]]);
const recipe = digest(readFileSync(new URL(import.meta.url)));
const requestRecord = encodeRecord('request', {
  runtime: R, package: provider.uuid, profile, workload: digest(source), compiler: recipe, llvm: digest('handwritten'), recipe,
  graph: [{ uuid: provider.uuid, name: provider.name, kind: 'package', version: '1.0.0', tree: id.toString('hex'),
    source: digest(Buffer.concat([project, source])), deps: [], weakDeps: [], extensions: [] }],
});
const K = digest(requestRecord);

function vector([, method, ordinal, , witness], index) {
  const template = [0, 97, 115, 109, 1, 0, 0, 0];
  const fixups = [];
  function part(id, body) {
    template.push(id, 0);
    const start = template.length;
    body();
    assert.ok(template.length - start < 128);
    template[start - 1] = template.length - start;
  }
  function patch(target, enc) {
    fixups.push({ area: section.WASM, encoding: enc, width: 64, offset: template.length, target, index: 0, addend: 0n });
    template.push(...Array(9).fill(128), 0);
  }
  const i = 127, j = 126;
  part(1, () => template.push(5, 96, 1, j, 1, j, 96, 0, 1, j, 96, 3, j, j, j, 1, j,
    96, 4, j, j, i, j, 1, j, 96, 1, j, 0));
  const declarations = [[1, 112, 4, 0], [2, 4, 0], [0, 0], [0, 1], [3, j, 1], [4, 0, 4]];
  part(2, () => {
    template.push(declarations.length);
    declarations.forEach((decl, k) => template.push(3, 106, 105, 116, 1, 48 + k, ...decl));
  });
  part(3, () => template.push(2, 2, 3));
  part(9, () => {
    template.push(1, 0, 0x42);
    patch(reference.ELEMENT_BASE, encoding.SLEB);
    template.push(11, 2, 2, 3);
  });
  part(10, () => {
    template.push(2);
    function body(emit) {
      const size = template.length;
      template.push(0, 0);
      emit();
      template.push(11);
      template[size] = template.length - size - 1;
    }
    body(() => {
      // The specialized entry traps if the live frame-cell referent disappears.
      template.push(0x42, 0, 0x29, 3);
      patch(reference.ROOT_CELL, encoding.ULEB);
      template.push(0x50, 4, 64, 0, 11, 0x20, 1, 0x42, method === 'f' ? 1 : 2, 0x7c);
    });
    body(() => template.push(16, 1, 32, 1, 41, 3, 0, 41, 3, 0, 32, 1, 16, 2, 16, 0));
  });
  const singleton = kind => ({ kind, symbol: null, type: null });
  fixups.push({ area: section.DATA, encoding: encoding.FIXED, width: 64, offset: 0,
    target: reference.DATA_ADDRESS, index: 8, addend: -1n });
  return encodeChunk({ ...target, runtime: R, request: K, ji: digest(ji), ordinal: index, slots: 2,
    template: Uint8Array.from(template), fixups, data: { align: 16, bytes: new Uint8Array(8) },
    imports: [singleton(binding.TABLE), singleton(binding.MEMORY),
      { kind: binding.FUNCTION, symbol: 0, type: 0 }, { kind: binding.FUNCTION, symbol: 1, type: 1 },
      singleton(binding.STACK), { kind: binding.LONGJMP, symbol: null, type: 4 }],
    roots: [{ kind: 1, ordinal: Number(ordinal) }],
    entries: [{ ordinal: Number(ordinal), witness, returnAbi: 2, invokeApi: 5, spec: 0, invoke: 1 }],
    step: index ? 1024 : 262144, stepOut: index ? 131072 : 1024 });
}
const chunks = keys.map(vector);
const manifestRecord = encodeRecord('manifest', {
  runtime: R, request: K, target, profile, providers: header.providers,
  required: header.required.map(id => ({ id, cache: null })), preferences: digest(header.preferences),
  ji: blob(ji), chunks: chunks.map(blob), omissions: [],
});
const expectedManifest = digest(manifestRecord);
await verifyPair({ runtimeRecord, requestRecord, manifestRecord, expectedRuntime: R, expectedRequest: K,
  expectedManifest, liveProfile: profile, ji, chunks });
const result = { R, K, expectedManifest, code: runtime.code, ji: blob(ji), chunks: chunks.map(blob), provider,
  flags: profile.codeFlags, identityAbi: runtime.identityAbi, omissions: [] };
console.log(JSON.stringify(result));
writeFileSync('receipt.json', JSON.stringify(result));
chunks.forEach((chunk, i) => writeFileSync('chunk-' + i, chunk));
