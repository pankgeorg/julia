// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { cpSync, renameSync, mkdirSync, readFileSync as read, readdirSync, rmSync, symlinkSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { builder } from './builder.mjs';
import { canonical } from './graph.mjs';
import { registry } from './registry.mjs';
import { releaseFor } from './release.mjs';
import { directory } from './inputs.mjs';
import { verifiedSources } from './sources.mjs';
import { decodeRecord } from '../pkgimage-format.mjs';
import { readPackageBundle } from '../pkgimage-web.mjs';
import { MemFS } from '../memfs.mjs';

const [prefix, releaseFile, scratch] = process.argv.slice(2);
mkdirSync(scratch);
const local = (store, options) => builder({ prefix, releaseFile, scratch: join(scratch, store), ...options });
const release = releaseFor(releaseFile);
const queue = local('primary');
const [dep, next, pkg, weak, leaf, missing] = registry;
function request(root, ...deps) {
  return { runtime: release.runtime, profile: 'default', package: root.uuid,
    packages: [root, ...deps].map(({ uuid, tree }) => ({ uuid, tree })) };
}
const original = request(pkg, dep);
const reversed = { ...original, packages: original.packages.toReversed() };
const changed = request(pkg, next);
const extension = request(pkg, dep, weak);
const key = q => queue.plan(q).key;
assert.equal(key(original), (await canonical(release, reversed)).key);
assert.equal(queue.plan(original).root.extensions[0].eligible, false);
assert.equal(queue.plan(extension).root.extensions[0].eligible, true);
assert.equal(new Set([original, changed, extension].map(key)).size, 3);
console.log('keys', release.runtime, key(original), key(changed), key(extension));

for (const [q, reason] of [
  [{ ...original, runtime: '0'.repeat(64) }, /runtime/],
  [{ ...original, profile: 'custom' }, /preference/],
  [{ ...original, project: 'local' }, /public inputs/],
  [request({ ...pkg, tree: '0'.repeat(40) }, dep), /registry tree/],
  [request(pkg), /missing coordinate/],
  [request(pkg, dep, dep), /duplicate/],
  [request(pkg, dep, leaf), /unreachable/],
  [request(missing), /unavailable library/],
]) {
  assert.throws(() => queue.submit(q), reason);
  console.log('rejected', String(reason));
}
const copy = join(scratch, 'copy');
cpSync(directory(pkg), copy, { recursive: true });
verifiedSources(pkg, copy);
writeFileSync(join(copy, 'src/WorldPkg.jl'), 'changed');
assert.throws(() => verifiedSources(pkg, copy), /unreviewed/);
rmSync(join(copy, 'src/WorldPkg.jl'));
symlinkSync(join(directory(pkg), 'src/WorldPkg.jl'), join(copy, 'src/WorldPkg.jl'));
assert.throws(() => verifiedSources(pkg, copy), /unsupported source file/);
rmSync(copy, { recursive: true });
assert.deepEqual(queue.stats.builds, []);
console.log('source mutation and symlink rejected before execution');

async function checkFailure(label, opts, error) {
  const failed = local(label, opts);
  await assert.rejects(failed.submit(original), error);
  assert.deepEqual(readdirSync(join(scratch, label)), []);
  console.log(label, 'rejected, scratch empty');
}

await checkFailure('timeout', { timeout: 1000 }, /worker timeout/);
await checkFailure('growth', { bytes: 1024 }, /worker size limit/);
const a = queue.submit(original);
assert.equal(a, queue.submit(reversed));
const first = await a;
await checkFailure('output', { bytes: first.receipt.dependency.ji.length + 256 }, /worker output limit/);
assert.deepEqual(queue.stats.builds, ['WorldDep', 'WorldPkg']);
assert.equal(queue.stats.joined, 1);
assert.deepEqual((await queue.submit(original)).receipt, first.receipt);
const ext = await queue.submit(extension);
assert.deepEqual(ext.receipt.dependency, first.receipt.dependency);
assert.deepEqual(queue.stats.builds, ['WorldDep', 'WorldPkg', 'WorldPkg']);
const second = await queue.submit(changed);
assert.notEqual(first.receipt.dependency.ji.sha256, second.receipt.dependency.ji.sha256);
assert.notEqual(first.receipt.image.ji.sha256, second.receipt.image.ji.sha256);
assert.deepEqual((await queue.submit(original)).receipt, first.receipt);
const independent = await local('independent').submit(reversed);
assert.equal(independent.receipt.image.expectedRequest, first.receipt.image.expectedRequest);
const single = await queue.submit(request(leaf));

globalThis.location = new URL('http://127.0.0.1/');
function admit({ dir, receipt }) {
  const fetchAsset = async url => new Response(read(join(dir, 'blobs', url.pathname.split('/').pop())),
    { headers: { 'content-type': 'application/octet-stream' } });
  return readPackageBundle({ base: '/blobs/', runtime: release.runtime, manifest: receipt.bundle },
    { boot: decodeRecord('runtime', release.runtimeRecord).code, fetchAsset });
}
for (const [label, result] of Object.entries({ first, ext, second, independent, single })) {
  const { receipt, dir } = result;
  (await admit(result)).mount(new MemFS());
  const manifest = decodeRecord('manifest', read(join(dir, 'blobs', receipt.image.expectedManifest)));
  const deps = manifest.required.filter(d => d.cache);
  assert.equal(deps.length, receipt.dependency ? 1 : 0);
  if (receipt.dependency) {
    assert.equal(deps[0].cache.manifest, receipt.dependency.expectedManifest);
    assert.deepEqual(deps[0].cache.ji, receipt.dependency.ji);
    assert.deepEqual(deps[0].id, receipt.dependency.provider);
  }
  console.log(label, JSON.stringify(receipt));
}
console.log('independent output hashes equal', independent.receipt.image.ji.sha256 === first.receipt.image.ji.sha256);
const oldDir = join(scratch, 'primary', key(request(dep)));
const moved = join(scratch, 'original-child');
renameSync(oldDir, moved);
cpSync(join(scratch, 'independent', key(request(dep))), oldDir, { recursive: true });
try {
  if (independent.receipt.dependency.expectedManifest !== first.receipt.dependency.expectedManifest) {
    await assert.rejects(queue.submit(original), /dependency manifest hash mismatch/);
    console.log('mixed dependency rejected');
  }
} finally {
  rmSync(oldDir, { recursive: true });
  renameSync(moved, oldDir);
}
assert.deepEqual((await queue.submit(original)).receipt, first.receipt);
for (const name of readdirSync(join(scratch, 'primary'))) assert.match(name, /^[0-9a-f]{64}$/);
console.log('PASS', JSON.stringify(queue.stats));
