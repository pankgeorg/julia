// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { generateKeyPairSync, sign, webcrypto } from 'node:crypto';
import { cpSync, mkdirSync, readFileSync as read, rmSync, writeFileSync } from 'node:fs';
import { createServer, request } from 'node:http';
import { join } from 'node:path';
import { setTimeout as sleep } from 'node:timers/promises';
import { builder } from '../pkgimage-builder/builder.mjs';
import { registry } from '../pkgimage-builder/registry.mjs';
import { releaseFor } from '../pkgimage-builder/release.mjs';
import { decodeRecord, sha256 } from '../pkgimage-format.mjs';
import { MemFS } from '../memfs.mjs';
import { readPackageBundle, packageDepot } from '../pkgimage-web.mjs';
import { blobType, indexType, signer } from './index.mjs';
import { bodyLimit, packageImageService, route } from './service.mjs';
import { objectStore } from './store.mjs';

const [prefix, s1, scratch, vectors] = process.argv.slice(2);
const releaseFile = join(s1, 'release.json');
const catalog = JSON.parse(read(join(s1, 'catalog.json')));
const release = releaseFor(releaseFile);
const { runtime } = release;
assert.equal(runtime, catalog.runtime);
assert.equal(release.recipe, catalog.recipe);
const boot = decodeRecord('runtime', release.runtimeRecord).code;
const { leaf, original, changed } = catalog.presets;
const { privateKey } = generateKeyPairSync('ed25519');
const signing = signer(privateKey);
const publicKey = await webcrypto.subtle.importKey('spki', signing.spki, 'Ed25519', false, ['verify']);

function signatureInput(index) {
  return new TextEncoder().encode('julia-wasi-package-image-index-v1\n' + JSON.stringify([
    1, index.runtime, index.request, index.generation, index.expires, index.keyId,
    index.manifest.sha256, index.manifest.length,
  ]));
}

async function verifyIndex(index, key, generation, now = Math.floor(Date.now() / 1000)) {
  assert.equal(index.version, 1);
  assert.equal(index.runtime, runtime);
  assert.equal(index.request, key);
  assert.equal(index.keyId, await sha256(signing.spki));
  assert.equal(index.generation, generation);
  assert(await webcrypto.subtle.verify('Ed25519', publicKey,
    Buffer.from(index.signature, 'hex'), signatureInput(index)), 'bad signature');
  assert(index.expires > now, 'expired');
  return index;
}

function copyReceipt(from, to, key) {
  cpSync(join(s1, 'check', from, key), join(scratch, to, key), { recursive: true });
}

function local(name, options) {
  return builder({ prefix, releaseFile, scratch: join(scratch, name), ...options });
}

function listen(server) {
  return new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(0, '127.0.0.1', () => resolve('http://127.0.0.1:' + server.address().port));
  });
}

function response(res, status, type = 'application/json', cache = 'no-store') {
  assert.equal(res.status, status);
  assert.equal(res.headers.get('content-type'), type);
  assert.equal(res.headers.get('cache-control'), cache);
  assert.equal(res.headers.get('location'), null);
  assert.equal(res.headers.get('set-cookie'), null);
  return res;
}

mkdirSync(scratch, { mode: 0o700 });
const queue = local('workers');
const initialKey = queue.plan(original).key;
const leafKey = queue.plan(leaf).key;
const dependencyKey = queue.plan({ ...original, package: original.packages[1].uuid,
  packages: [original.packages[1]] }).key;
for (const key of [initialKey, dependencyKey]) {
  copyReceipt('primary', 'workers', key);
  copyReceipt('independent', 'alternate', key);
}
const objects = join(scratch, 'objects');
const store = objectStore(objects, signing);
const service = packageImageService({ release, queue, store, maxJobs: 1, startBurst: 1, startWindow: 120 });
const prebuilt = await service.prewarm(original);
assert.deepEqual(queue.stats, { builds: [], hits: 2, joined: 0 });
const receiptDir = join(scratch, 'workers', initialKey);
const receiptFile = join(receiptDir, 'receipt.json');
const receiptBytes = read(receiptFile);
const { replay, ...withoutReplay } = JSON.parse(receiptBytes);
const otherReplay = JSON.parse(read(join(scratch, 'alternate', initialKey, 'receipt.json'))).replay;
assert.notDeepEqual(replay.binding.bundle, otherReplay.binding.bundle);
assert.notDeepEqual(replay.binding.child, otherReplay.binding.child);
const unsigned = objectStore(join(scratch, 'unsigned'), {
  ...signing, issue() { assert.fail('signer called without matching replay'); },
});
const rejected = packageImageService({ release, queue, store: unsigned });
try {
  for (const receipt of [
    withoutReplay,
    { ...withoutReplay, replay: otherReplay },
    { ...withoutReplay, replay: { ...replay, binding: { ...replay.binding, child: otherReplay.binding.child } } },
    { ...withoutReplay, replay: { ...replay, binding: { ...replay.binding, recipe: '0'.repeat(64) } } },
  ]) {
    writeFileSync(receiptFile, JSON.stringify(receipt));
    await assert.rejects(rejected.prewarm(original), /missing or mismatched clean replay evidence/);
    assert.throws(() => unsigned.publish(runtime, initialKey, { receipt, dir: receiptDir }),
      /missing or mismatched clean replay evidence/);
    assert.equal(unsigned.index(runtime, initialKey), undefined);
    assert.equal(unsigned.read(receipt.bundle.sha256), undefined);
  }
} finally {
  writeFileSync(receiptFile, receiptBytes);
}
assert.deepEqual(queue.stats.builds, []);
console.log('missing replay and mismatched bundle, child or recipe rejected before signing or publication');
const upstream = await service.listen(0);
const listing = '/registry/23338594-aafe-5451-b93e-139f81909106/' + 'a'.repeat(40) + '\n';
const digestType = 'public, max-age=31536000, immutable';
const imageRequests = [];
let imageRoute = false;
const sameOrigin = createServer((req, res) => {
  if (imageRoute && req.url.startsWith('/julia-pkgimages/')) {
    imageRequests.push(req.url);
    const headers = {};
    if (req.headers['content-type']) headers['content-type'] = req.headers['content-type'];
    const proxy = request(upstream + req.url, { method: req.method, headers }, reply => {
      res.writeHead(reply.statusCode, reply.headers);
      reply.pipe(res);
    });
    proxy.on('error', error => res.destroy(error));
    req.pipe(proxy);
    return;
  }
  if (req.url === '/julia-pkg/registries') {
    res.writeHead(200, { 'content-type': 'text/plain' }).end(listing);
    return;
  }
  const bytes = Buffer.from('local source proxy fixture\n');
  if (req.url === '/julia-pkg' + listing.trim() ||
      req.url === '/julia-pkg/artifact/' + 'b'.repeat(40) ||
      req.url === '/julia-pkg/package/6a6303fe-f481-432f-a8ae-8829453b6424/' + 'c'.repeat(40)) {
    res.writeHead(200, { 'content-type': blobType }).end(bytes);
    return;
  }
  res.writeHead(404, { 'content-type': 'text/plain' }).end('miss\n');
});
const origin = await listen(sameOrigin);
globalThis.location = new URL(origin);
const http = (path, init = {}) => fetch(origin + path, { redirect: 'manual', credentials: 'omit', ...init });
const post = (value, type = 'application/json', base = origin) => fetch(base + route + 'build', {
  method: 'POST', redirect: 'manual', credentials: 'omit',
  headers: { 'content-type': type }, body: typeof value === 'string' ? value : JSON.stringify(value),
});
const indexPath = (key, r = runtime) => route + 'index/' + r + '/' + key;
const shaPath = digest => route + 'sha256/' + digest;

async function admit(index) {
  const reads = new Map();
  const admitted = await readPackageBundle({ base: route + 'sha256/', runtime, manifest: index.manifest }, {
    boot,
    fetchAsset: async (url, init) => {
      assert.equal(init.redirect, 'error');
      assert.equal(init.credentials, 'omit');
      const res = response(await fetch(url, init), 200, blobType, digestType);
      const bytes = Buffer.from(await res.arrayBuffer());
      const digest = url.pathname.split('/').pop();
      assert.equal(res.headers.get('content-length'), String(bytes.length));
      assert.equal(await sha256(bytes), digest);
      reads.set(digest, bytes);
      return new Response(bytes, { headers: { 'content-type': blobType } });
    },
  });
  const fs = new MemFS();
  admitted.mount(fs);
  assert(fs.walk(packageDepot, false, 'package depot').node);
  return reads;
}

async function fetchIndex(key, generation) {
  const res = response(await http(indexPath(key)), 200, indexType);
  return verifyIndex(await res.json(), key, generation);
}

async function sourceSnapshot() {
  const paths = ['/julia-pkg/registries', '/julia-pkg' + listing.trim(),
    '/julia-pkg/package/6a6303fe-f481-432f-a8ae-8829453b6424/' + 'c'.repeat(40),
    '/julia-pkg/artifact/' + 'b'.repeat(40), '/julia-pkg/unknown'];
  return Promise.all(paths.map(async path => {
    const res = await http(path);
    return [res.status, res.headers.get('content-type'), await res.text()];
  }));
}

try {
  const before = await sourceSnapshot();
  assert.deepEqual(before.map(x => x[0]), [200, 200, 200, 200, 404]);
  imageRoute = true;
  assert.deepEqual(await sourceSnapshot(), before);
  assert.equal(imageRequests.length, 0);
  console.log('same origin: registry listing, registry object, package, artifact and package miss unchanged');

  const first = await fetchIndex(initialKey, 1);
  assert.deepEqual(first.manifest, prebuilt.manifest);
  const oldBlobs = await admit(first);
  console.log('prebuilt', initialKey, first.manifest.sha256, 'verified blobs', oldBlobs.size, 'worker builds', queue.stats.builds.length);

  const missing = registry.find(entry => entry.name === 'MissingLib');
  const terminal = { runtime, profile: 'default', package: missing.uuid,
    packages: [{ uuid: missing.uuid, tree: missing.tree }] };
  for (const invalid of [terminal, terminal,
    { ...leaf, project: '/home/private/Project.toml' },
    { ...leaf, packages: [{ ...leaf.packages[0], path: 'file:///private' }] },
    { ...leaf, packages: [{ ...leaf.packages[0], url: 'https://private.invalid/repo' }] },
    { ...leaf, packages: [{ ...leaf.packages[0], tree: 'f'.repeat(40) }] },
    { ...leaf, preferences: { local: true } }, { ...leaf, profile: 'private' },
    { ...leaf, runtime: 'f'.repeat(64) },
  ]) assert.deepEqual(await response(await post(invalid), 404).json(), { status: 'unsupported' });
  assert.equal(service.stats.negativeHits, 1);
  assert.equal(service.stats.submitted, 0);
  for (const path of [indexPath(leafKey), indexPath(leafKey, '0'.repeat(64)),
    shaPath('0'.repeat(64)), route + 'sha256/short', route + 'missing', indexPath(leafKey) + '?query',
  ]) assert.deepEqual(await response(await http(path), 404).json(), { status: 'miss' });
  await response(await post(leaf, 'text/html'), 415).json();
  await response(await post('{'), 400).json();
  await response(await post('x'.repeat(bodyLimit + 1), 'application/json', upstream), 413).json();
  const stream = new ReadableStream({ start(c) {
    c.enqueue(new Uint8Array(bodyLimit));
    c.enqueue(new Uint8Array(1));
    c.close();
  } });
  await response(await http(route + 'build', { method: 'POST', body: stream, duplex: 'half',
    headers: { 'content-type': 'application/json' } }), 413).json();
  const method = response(await http(route + 'build'), 405);
  assert.equal(method.headers.get('allow'), 'POST');
  await method.json();
  await response(await fetch(upstream + indexPath(initialKey), {
    headers: { authorization: 'fixture' },
  }), 403).json();
  await new Promise((resolve, reject) => {
    const raw = request(upstream + indexPath(initialKey), { headers: { host: 'localhost:80' } }, res => {
      try {
        assert.equal(res.statusCode, 403);
        assert.equal(res.headers['cache-control'], 'no-store');
        res.resume().once('end', resolve);
      } catch (error) {
        reject(error);
      }
    });
    raw.once('error', reject).end();
  });
  console.log('terminal and private inputs: 404; negative cache hit; bounded bodies, media types and misses verified');

  const [a, b] = await Promise.all([post(leaf), post(leaf)]);
  for (const res of [a, b, await http(indexPath(leafKey))]) {
    assert.equal(response(res, 202).headers.get('retry-after'), '1');
    assert.deepEqual(await res.json(), { status: 'pending', runtime, request: leafKey });
  }
  const full = response(await post(changed), 429);
  assert.equal(full.headers.get('retry-after'), '1');
  assert.equal((await full.json()).status, 'queue-full');
  assert.equal(service.stats.joined, 1);
  let ready;
  for (let attempt = 0; attempt < 120; attempt++) {
    const res = await http(indexPath(leafKey));
    if (res.status === 200) {
      ready = await verifyIndex(await response(res, 200, indexType).json(), leafKey, 1);
      break;
    }
    const delay = Number(response(res, 202).headers.get('retry-after'));
    await res.json();
    await sleep(delay * 1000);
  }
  assert(ready, 'demand build did not finish');
  const demandBlobs = await admit(ready);
  assert.equal(service.stats.submitted, 1);
  assert.equal(service.stats.failed, 0);
  assert.deepEqual(queue.stats.builds, ['PCLeaf']);
  await verifyIndex(await response(await post(leaf), 200, indexType).json(), leafKey, 1);
  const limited = response(await post(changed), 429);
  assert(Number(limited.headers.get('retry-after')) > 0);
  assert.equal((await limited.json()).status, 'rate-limited');
  console.log('demand', leafKey, ready.manifest.sha256, 'verified blobs', demandBlobs.size,
    'S1', JSON.stringify(queue.stats), 'HTTP', JSON.stringify(service.stats));

  const alternate = local('alternate');
  const replacement = await alternate.submit(original);
  assert.deepEqual(alternate.stats, { builds: [], hits: 2, joined: 0 });
  const tiny = objectStore(join(scratch, 'tiny-store'), signing, { byteLimit: 1024 });
  assert.throws(() => tiny.publish(runtime, initialKey, replacement), /quota/);
  assert.equal(tiny.index(runtime, initialKey), undefined);
  const incoming = join(replacement.dir, 'blobs', replacement.receipt.image.ji.sha256);
  const correct = read(incoming);
  try {
    writeFileSync(incoming, Buffer.alloc(correct.length));
    assert.throws(() => store.publish(runtime, initialKey, replacement, { advance: true }), /corrupt object/);
    assert.deepEqual((await fetchIndex(initialKey, 1)).manifest, first.manifest);
  } finally {
    writeFileSync(incoming, correct);
  }
  const inFlight = response(await http(indexPath(initialKey)), 200, indexType);
  const promoted = store.publish(runtime, initialKey, replacement, { advance: true });
  assert.equal(promoted.generation, 2);
  assert.equal(promoted.manifest.sha256, replacement.receipt.bundle.sha256);
  const prior = await verifyIndex(await inFlight.json(), initialKey, 1);
  assert.deepEqual(prior.manifest, first.manifest);
  const after = await fetchIndex(initialKey, 2);
  assert.deepEqual(after.manifest, promoted.manifest);
  assert.notDeepEqual(prior.manifest, after.manifest);
  const nowBlobs = await admit(after);
  assert.equal(nowBlobs.size, oldBlobs.size);
  assert.deepEqual(await admit(prior), oldBlobs);
  assert.equal(store.publish(runtime, initialKey, replacement, { advance: true }).generation, 2);
  assert.equal(store.publish(runtime, initialKey, await queue.submit(original)).generation, 2);
  const priorBytes = read(join(objects, 'sha256', prior.manifest.sha256));
  assert.deepEqual(priorBytes, oldBlobs.get(prior.manifest.sha256));
  const oldFile = join(objects, 'sha256', prior.manifest.sha256);
  const displaced = oldFile + '.displaced';
  cpSync(oldFile, displaced);
  try {
    rmSync(oldFile);
    writeFileSync(oldFile, Buffer.alloc(priorBytes.length));
    await response(await http(shaPath(prior.manifest.sha256)), 503).json();
  } finally {
    rmSync(oldFile);
    cpSync(displaced, oldFile);
    rmSync(displaced);
  }
  const restartStage = join(objects, 'index', '.stage-00000000-0000-0000-0000-000000000000');
  writeFileSync(restartStage, 'partial');
  await service.close();
  const copied = join(scratch, 'copied-objects');
  cpSync(objects, copied, { recursive: true });
  const selected = runtime + '-' + initialKey;
  const copiedIndex = join(copied, 'index', selected);
  await verifyIndex(prior, initialKey, 1);
  writeFileSync(copiedIndex, JSON.stringify(prior));
  const child = replacement.receipt.dependency.ji.sha256;
  const childPath = join(copied, 'sha256', child);
  const childBytes = nowBlobs.get(child);
  assert(childBytes);
  rmSync(childPath);
  assert.throws(() => objectStore(copied, signing), { code: 'ENOENT' });
  writeFileSync(childPath, Buffer.alloc(childBytes.length));
  assert.throws(() => objectStore(copied, signing), /corrupt object/);
  writeFileSync(childPath, childBytes);
  const reopened = objectStore(copied, signing);
  assert.throws(() => read(join(copied, 'index', '.stage-00000000-0000-0000-0000-000000000000')),
    { code: 'ENOENT' });
  assert.deepEqual(JSON.parse(read(copiedIndex)), promoted);
  assert.deepEqual((await verifyIndex(reopened.index(runtime, initialKey), initialKey, 2)).manifest, after.manifest);
  assert.deepEqual(reopened.read(prior.manifest.sha256), priorBytes);
  rmSync(copiedIndex);
  objectStore(copied, signing);
  assert.deepEqual(JSON.parse(read(copiedIndex)), promoted);
  const legacy = join(scratch, 'legacy-objects');
  mkdirSync(join(legacy, 'index'), { recursive: true });
  writeFileSync(join(legacy, 'index', selected), JSON.stringify(prior));
  assert.throws(() => objectStore(legacy, signing), /missing trusted generation/);
  objectStore(objects, signing);
  assert.throws(() => read(restartStage), { code: 'ENOENT' });
  console.log('generations', prior.generation, prior.manifest.sha256, '->', after.generation, after.manifest.sha256,
    'old closure retained; corrupt candidate and over-quota publication rejected');
  console.log('restart: missing or corrupt child and legacy pointer rejected; stale and missing pointers recovered at generation 2');

  const failingQueue = local('timeout', { timeout: 1000 });
  const errors = [];
  const observedQueue = {
    ...failingQueue,
    async submit(input) {
      try {
        return await failingQueue.submit(input);
      } catch (error) {
        errors.push(error.message);
        throw error;
      }
    },
  };
  const failing = packageImageService({ release, queue: observedQueue, store: reopened, failureDelay: 5 });
  const failedOrigin = await failing.listen(0);
  try {
    await response(await post(changed, 'application/json', failedOrigin), 202).json();
    const waitPath = failedOrigin + indexPath(failingQueue.plan(changed).key);
    const deadline = AbortSignal.timeout(90000);
    let remaining;
    for (;;) {
      const res = await fetch(waitPath, { signal: deadline });
      if (res.status === 503) {
        remaining = Number(response(res, 503).headers.get('retry-after'));
        assert(remaining > 0);
        assert.equal((await res.json()).status, 'retry');
        break;
      }
      await response(res, 202).json();
      await sleep(100, null, { signal: deadline });
    }
    const backoff = response(await post(changed, 'application/json', failedOrigin), 503);
    assert.equal((await backoff.json()).status, 'retry');
    assert.equal(failing.stats.submitted, 1);
    await sleep(remaining * 1000 + 100);
    await response(await post(changed, 'application/json', failedOrigin), 202).json();
  } finally {
    await failing.close();
  }
  assert.deepEqual(failingQueue.stats.builds, ['WorldDep', 'WorldDep']);
  assert.deepEqual(errors, ['worker timeout', 'worker timeout']);
  assert.equal(failing.stats.failed, 2);
  console.log('transient worker timeout: pending, 503 backoff, then one admitted retry');

  const verifyAt = Math.floor(Date.now() / 1000);
  const good = signing.issue(after, verifyAt + 300);
  const expired = signing.issue(after, verifyAt - 1);
  const wrongKey = { ...good, signature: sign(null, signatureInput(good),
    generateKeyPairSync('ed25519').privateKey).toString('hex') };
  await verifyIndex(good, initialKey, 2, verifyAt);
  await assert.rejects(verifyIndex(expired, initialKey, 2, verifyAt), /expired/);
  await assert.rejects(verifyIndex(wrongKey, initialKey, 2, verifyAt), /bad signature/);
  if (vectors) {
    mkdirSync(vectors, { recursive: true });
    const data = { good, expired, 'wrong-key': wrongKey, verification: {
      verifyAt, runtime, request: initialKey, minimumGeneration: 2, keyId: signing.keyId,
      publicKeySpki: signing.spki.toString('base64'),
    } };
    for (const [name, value] of Object.entries(data))
      writeFileSync(join(vectors, name + '.json'), JSON.stringify(value, null, 2) + '\n');
  }
  console.log('Ed25519 verification vectors: good accepted, expired and wrong-key rejected');
  console.log('PASS');
} finally {
  await new Promise(resolve => sameOrigin.close(resolve));
  await service.close();
}
