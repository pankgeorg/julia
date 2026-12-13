// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { readFileSync as read, writeFileSync as write, globSync, mkdirSync } from 'node:fs';
import { decodeChunk, encodeRecord, readJiHeader } from '../../pkgimage-format.mjs';
import { emit, hash, helper, leafProfile } from '../../pkgimage-emit.mjs';

const exe = process.argv[2];
const input = name => JSON.parse(read(name + '.json'));
const { release } = input('WorldPkg');
const bits = release.target.pointerBits;
const word = bits === 64 ? 'j' : 'i';
release.symbols = [
  helper('__multi3', 'v' + word + 'jjjj'), helper('ijl_box_int' + bits, word + word),
  helper('ijl_get_pgcstack', word), helper('ijl_invoke', word.repeat(3) + 'i' + word),
  helper('jl_wasm_safepoint_poll', 'v' + word), helper('jl_wasm_stack_check', 'v'),
];
const runtimeRecord = encodeRecord('runtime', release);
const runtime = hash(runtimeRecord);
write('runtime.bin', runtimeRecord);
const graph = ['WorldDep', 'WorldPkg', 'PCWeak'].map(name => {
  const { tree } = input(name);
  const dir = 'original/sources/' + name;
  const source = hash(Buffer.concat(globSync(dir + '/**/*.{toml,jl}').sort().map(file => read(file))));
  const ji = read(globSync('original/compiled/*/' + name + '/*.ji')[0]);
  const { uuid } = readJiHeader(ji, release).providers[0];
  return { uuid, name, tree, source, kind: 'package', version: '0.1.0', deps: [], weakDeps: [], extensions: [] };
});
const [dep, pkg, weak] = graph;
pkg.deps.push(dep.uuid);
pkg.weakDeps.push(weak.uuid);
pkg.extensions.push({ name: 'WorldExt', triggers: [weak.uuid], eligible: true });

async function build({ name, uuid }, graph, dependency) {
  const cache = globSync('original/compiled/*/' + name + '/*.ji')[0];
  const requestRecord = encodeRecord('request', { ...input(name).request,
    runtime, package: uuid, graph, profile: leafProfile });
  const result = await emit({ exe, cache, runtimeRecord, requestRecord, dependency });
  const { receipt, manifestRecord, chunks } = result;
  console.log(name, JSON.stringify(receipt));
  assert.equal(receipt.requests, 0);
  if (name === 'WorldDep') {
    assert.deepEqual(receipt.omissions, [{ ordinal: 2, reason: 'ABI' }]);
  } else {
    assert.deepEqual(receipt.omissions, [{ ordinal: 2, reason: 'ROOT' }, { ordinal: 4, reason: 'ROOT' },
      { ordinal: 11, reason: 'IDENTITY' }, { ordinal: 13, reason: 'ABI' }]);
    assert.deepEqual(chunks.map(c => decodeChunk(c).entries[0].ordinal), [6, 8, 10]);
    const caller = decodeChunk(chunks[2]);
    assert.deepEqual(caller.roots.map(r => r.kind), [1, 3, 4]);
    assert.equal(caller.roots[1].ordinal, caller.roots[2].ordinal);
    assert.ok(caller.imports.some(b => release.symbols[b.symbol]?.name === 'ijl_invoke'));
    const repeat = await emit({ exe, cache, runtimeRecord, requestRecord, dependency, noise: 6000 });
    assert.deepEqual(repeat.manifestRecord, manifestRecord);
    assert.deepEqual(repeat.chunks, chunks);
  }
  const dir = cache + '.wasm/';
  mkdirSync(dir);
  write(dir + 'request.bin', requestRecord);
  write(dir + 'manifest.bin', manifestRecord);
  const bytes = JSON.stringify(receipt, null, 2) + '\n';
  write(dir + 'receipt.json', bytes);
  write(name + '.pin', hash(bytes) + '\n');
  chunks.forEach((bytes, i) => {
    write(dir + 'chunk-' + i + '.bin', bytes);
    const c = decodeChunk(bytes);
    const helpers = c.imports.filter(b => b.kind === 0).map(b => release.symbols[b.symbol].name);
    console.log(JSON.stringify({ ordinal: c.entries[0].ordinal, roots: c.roots, helpers }));
  });
  return { cache, ji: read(cache), requestRecord, manifestRecord, chunks };
}
const dependency = await build(dep, [dep]);
await build(pkg, graph, dependency);
