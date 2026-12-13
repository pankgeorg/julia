// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { globSync, readFileSync as read, writeFileSync as write } from 'node:fs';
import { decodeChunk, encodeRecord, readJiHeader } from '../../pkgimage-format.mjs';
import { blob, hash, emit, leafProfile } from '../../pkgimage-emit.mjs';
import { symbols } from '../guest-pkgimage-emit/symbols.mjs';

const exe = process.argv[2];
const input = name => JSON.parse(read(name + '.json'));
const { release } = input('PCLeaf');
release.symbols = symbols(release.target.pointerBits);
const runtimeRecord = encodeRecord('runtime', release);
function save(bytes) {
  const ref = blob(bytes);
  write('public/blobs/' + ref.sha256, bytes);
  return ref;
}
const runtime = save(runtimeRecord);
const config = { project: ['Project.toml', 'Manifest.toml'].map(file =>
  ({ path: '/project/' + file, text: read('project/' + file, 'utf8') })) };

async function build(name, child) {
  const { tree, request } = input(name);
  const [cache] = globSync('depot/compiled/*/' + name + '/*.ji');
  const ji = read(cache);
  const { uuid } = readJiHeader(ji, release).providers[0];
  const files = globSync('depot/packages/' + name + '/**/*.{toml,jl}').sort();
  const source = hash(Buffer.concat(files.map(path => read(path))));
  const root = { uuid, name, tree, source, kind: 'package', version: '0.1.0',
    deps: [], weakDeps: [], extensions: [] };
  if (child) {
    root.deps.push(child.root.uuid);
    root.weakDeps.push('fc32336fac004572b41f11f295e8c362');
    root.extensions.push({ name: 'WorldExt', triggers: root.weakDeps, eligible: false });
  }
  const graph = child ? [child.root, root] : [root];
  const requestRecord = encodeRecord('request', { ...request, runtime: runtime.sha256,
    package: uuid, graph, profile: leafProfile });
  const result = await emit({ exe, cache, runtimeRecord, requestRecord, dependency: child });
  const { receipt, manifestRecord, chunks } = result;
  console.log(name, JSON.stringify(receipt));
  assert.equal(receipt.requests, 0);
  assert.equal(receipt.emitted, { PCLeaf: 1, WorldDep: 0, WorldPkg: 3 }[name]);
  const entry = { request: save(requestRecord), image: save(manifestRecord), ji: cache.slice(6),
    sources: files.map(file => ({ path: file.slice(6), ...save(read(file)) })) };
  assert.deepEqual(save(ji), receipt.ji);
  assert.deepEqual(chunks.map(save), receipt.chunks);
  if (chunks.length) {
    const bundle = { version: child ? 2 : 1, runtime, ...entry, dependency: child?.entry };
    const manifest = save(JSON.stringify(bundle));
    const boxes = chunks.map(bytes => {
      const c = decodeChunk(bytes);
      const box = c.imports.findIndex(b => b.kind === 0 &&
        release.symbols[b.symbol].name === 'ijl_box_int' + release.target.pointerBits);
      assert.ok(box >= 0);
      return box;
    });
    const traces = child ? [[33], [22, 72], [5, 15, 26, 7, 17, 28]] : [[333833500, 14]];
    config[name] = { pin: { base: '/assets/blobs/', runtime: runtime.sha256, manifest },
      boxes, traces, entry, dependency: child?.entry, corrupt: child ? child.receipt.ji : receipt.chunks[0] };
    if (child) config[name].mixed = save(JSON.stringify({ ...bundle, dependency: config.PCLeaf.entry }));
    console.log(name, 'pin', manifest.sha256, 'boxes', boxes);
  }
  return { root, cache, requestRecord, manifestRecord, ji, chunks, entry, receipt };
}

await build('PCLeaf');
const lean = globSync('lean/compiled/*/PCLeaf/*.ji');
assert.equal(lean.length, 1);
config.PCLeaf.leanData = { path: '/fallback/' + lean[0].slice(5), url: '/assets/lean.ji' };
write('public/lean.ji', read(lean[0]));
await build('WorldPkg', await build('WorldDep'));
write('public/config.json', JSON.stringify(config));
