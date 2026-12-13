// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { existsSync, mkdirSync, readFileSync as read, renameSync, rmSync, writeFileSync } from 'node:fs';
import { join, resolve } from 'node:path';
import { blob, hash, leafProfile } from '../pkgimage-emit.mjs';
import { decodeRecord, readJiHeader, verifyPair } from '../pkgimage-format.mjs';
import { verifiedDependency } from '../pkgimage-load.mjs';
import { resolve as graphFor } from './graph.mjs';
import { inputs } from './inputs.mjs';
import { recover, stage, worker } from './process.mjs';
import { recipeFor, releaseFor } from './release.mjs';
import { replayBinding, requireReplay } from './replay-evidence.mjs';

function describe(job, pair, child) {
  const blobs = new Map(child?.blobs);
  function put(bytes) {
    const ref = blob(bytes);
    blobs.set(ref.sha256, bytes);
    return ref;
  }
  const { root, requestRecord, runtimeRecord, sources, path } = job;
  const entry = { request: put(requestRecord), image: put(pair.manifestRecord), ji: path,
    sources: sources.filter(s => s.path.startsWith('packages/' + root.name + '/'))
      .map(s => ({ path: s.path, ...put(s.bytes) })) };
  put(pair.ji);
  pair.chunks.forEach(put);
  const bundle = { version: child ? 2 : 1, runtime: put(runtimeRecord), ...entry };
  if (child) bundle.dependency = child.entry;
  const pin = pair.chunks.length ? put(Buffer.from(JSON.stringify(bundle))) : null;
  return { pin, blobs, entry };
}

async function validate(job, pair) {
  const { runtimeRecord, requestRecord, dependency } = job;
  const verified = await verifyPair({ ...pair, runtimeRecord, requestRecord, liveProfile: leafProfile,
    expectedRuntime: hash(runtimeRecord), expectedRequest: hash(requestRecord),
    expectedManifest: pair.receipt.expectedManifest });
  await verifiedDependency(verified, runtimeRecord, dependency);
  const { manifest, runtime } = verified;
  assert.equal(readJiHeader(pair.ji, runtime).preferences.length, 0);
  assert.equal(manifest.providers.length, 1);
  assert.deepEqual(pair.receipt.provider, manifest.providers[0]);
  assert.deepEqual(pair.receipt.ji, manifest.ji);
  assert.deepEqual(pair.receipt.chunks, manifest.chunks);
  assert.deepEqual(pair.receipt.omissions, manifest.omissions);
  assert.equal(pair.receipt.expectedRequest, manifest.request);
  assert.equal(pair.receipt.expectedRuntime, manifest.runtime);
  assert.equal(pair.receipt.requests, 0);
  assert.equal(pair.chunks.length, { WorldDep: 0, PCLeaf: 1, WorldPkg: 3 }[job.root.name]);
}

function publish(scratch, key, result) {
  const temp = stage(scratch, key);
  try {
    mkdirSync(join(temp, 'blobs'));
    for (const [digest, bytes] of result.blobs) writeFileSync(join(temp, 'blobs', digest), bytes);
    writeFileSync(join(temp, 'receipt.json'), JSON.stringify(result.receipt, null, 2) + '\n');
    renameSync(temp, result.dir);
  } finally {
    rmSync(temp, { recursive: true, force: true });
  }
}

async function reuse(dir, job, child, recipe) {
  const receipt = JSON.parse(read(join(dir, 'receipt.json')));
  const get = digest => {
    if (typeof digest !== 'string' || !/^[0-9a-f]{64}$/.test(digest)) throw Error('invalid blob');
    const data = read(join(dir, 'blobs', digest));
    if (hash(data) !== digest) throw Error('corrupt builder blob');
    return data;
  };
  const manifestRecord = get(receipt.image.expectedManifest);
  const manifest = decodeRecord('manifest', manifestRecord);
  const pair = { receipt: receipt.image, manifestRecord, ji: get(manifest.ji.sha256),
    chunks: manifest.chunks.map(c => get(c.sha256)) };
  await validate(job, pair);
  const result = describe(job, pair, child);
  assert.deepEqual(receipt.bundle, result.pin);
  assert.deepEqual(receipt.dependency, child?.receipt.image);
  assert.deepEqual(receipt.sourceTriggers, job.triggers);
  requireReplay(receipt.replay, replayBinding(recipe, result.pin, pair.receipt, child?.receipt.image));
  for (const digest of result.blobs.keys()) get(digest);
  return { ...result, receipt, pair };
}

export function builder({ prefix, releaseFile, scratch, timeout, bytes }) {
  const release = releaseFor(releaseFile);
  if (timeout !== undefined && (!Number.isSafeInteger(timeout) || timeout < 1 || timeout > 120000))
    throw Error('invalid worker timeout');
  if (bytes !== undefined && (!Number.isSafeInteger(bytes) || bytes < 1 || bytes > (4 << 20)))
    throw Error('invalid worker limit');
  const options = { scratch: resolve(scratch), wasm: resolve(prefix, 'bin/julia.wasm'), timeout, bytes };
  assert.deepEqual(blob(read(options.wasm)), decodeRecord('runtime', release.runtimeRecord).code, 'wrong boot');
  mkdirSync(options.scratch, { recursive: true, mode: 0o700 });
  recover(options.scratch);
  const pending = new Map();
  const stats = { builds: [], hits: 0, joined: 0 };
  let tail = Promise.resolve();

  function checkRecipe() {
    if (recipeFor(release.stdlib) !== release.recipe) throw Error('builder changed, restart coordinator');
  }

  async function build(resolved) {
    const { root, graph, key } = resolved;
    const job = inputs(resolved, release.runtimeRecord);
    job.stdlib = release.stdlib;
    job.triggers = graph.filter(n => n.name === 'PCWeak');
    let child;
    if (root.deps.length) {
      const uuid = root.deps[0];
      const { tree } = graph.find(p => p.uuid === uuid);
      child = await build(plan({ runtime: release.runtime, profile: 'default', package: uuid, packages: [{ uuid, tree }] }));
      job.dependency = { ...child.pair, requestRecord: child.requestRecord, path: child.entry.ji };
    }
    checkRecipe();
    const dir = join(options.scratch, key);
    if (existsSync(dir)) {
      const result = await reuse(dir, job, child, release.recipe);
      stats.hits++;
      return { ...result, dir, requestRecord: job.requestRecord };
    }
    if (stats.builds.length === 64) stats.builds.shift();
    stats.builds.push(root.name);
    const pair = await worker({ ...options, key }, { ...job, mode: 'produce' });
    await validate(job, pair);
    const output = describe(job, pair, child);
    const dependency = child?.receipt.image;
    const binding = replayBinding(release.recipe, output.pin, pair.receipt, dependency);
    const witness = await worker({ ...options, key }, { ...job, mode: 'replay', pair });
    const replay = { binding, witness };
    requireReplay(replay, binding);
    const receipt = { image: pair.receipt, bundle: output.pin, dependency, sourceTriggers: job.triggers, replay };
    const result = { ...output, receipt, pair, dir, requestRecord: job.requestRecord };
    checkRecipe();
    publish(options.scratch, key, result);
    return result;
  }

  function plan(input) {
    checkRecipe();
    const resolved = graphFor(release, input);
    return { ...resolved, key: hash(resolved.requestRecord) };
  }

  function submit(input) {
    const resolved = plan(input);
    const { key } = resolved;
    if (pending.has(key)) {
      stats.joined++;
      return pending.get(key);
    }
    if (pending.size >= 16) throw Error('queue full');
    const task = tail.then(() => build(resolved)).then(({ receipt, dir }) => ({ receipt, dir }))
      .finally(() => pending.delete(key));
    pending.set(key, task);
    tail = task.catch(() => {});
    return task;
  }
  return { submit, stats, plan, runtime: release.runtime };
}
