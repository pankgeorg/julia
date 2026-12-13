// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import {
  closeSync, constants, fstatSync, fsyncSync, linkSync, lstatSync, mkdirSync, openSync,
  readSync, readdirSync, renameSync, unlinkSync, writeFileSync,
} from 'node:fs';
import { randomUUID } from 'node:crypto';
import { join } from 'node:path';
import { hash } from '../pkgimage-emit.mjs';
import { replayBinding, requireReplay } from '../pkgimage-builder/replay-evidence.mjs';
import { decodeRecord } from '../pkgimage-format.mjs';
import { fixedHex, limits, MiB, uint } from '../pkgimage-wire.mjs';
import { indexLimit } from './index.mjs';

const blobLimit = 4 * MiB;
const bundleLimit = 16 * MiB;
const maxObjects = 4096;
const temporary = /^\.stage-[0-9a-f-]{36}$/;
const indexName = /^[0-9a-f]{64}-[0-9a-f]{64}$/;

function boundedRead(path, limit) {
  const fd = openSync(path, constants.O_RDONLY | constants.O_NOFOLLOW | constants.O_NONBLOCK);
  try {
    const { size } = checkedFile(fstatSync(fd), limit);
    const bytes = Buffer.alloc(size);
    for (let offset = 0; offset < size;) {
      const count = readSync(fd, bytes, offset, size - offset, null);
      if (!count) throw Error('short object read');
      offset += count;
    }
    return bytes;
  } finally {
    closeSync(fd);
  }
}

function checkedFile(info, limit) {
  if (!info.isFile() || info.size > limit) throw Error('invalid object file');
  return info;
}

function readBlob(path, digest, limit) {
  const bytes = boundedRead(path, limit);
  if (hash(bytes) !== digest) throw Error('corrupt object');
  return bytes;
}

function syncDirectory(path) {
  const fd = openSync(path, constants.O_RDONLY | constants.O_DIRECTORY);
  try { fsyncSync(fd); } finally { closeSync(fd); }
}

function install(directory, name, bytes, immutable) {
  const path = join(directory, name);
  const stage = join(directory, '.stage-' + randomUUID());
  const fd = openSync(stage, 'wx', immutable ? 0o400 : 0o600);
  let renamed = false;
  try {
    try {
      writeFileSync(fd, bytes);
      fsyncSync(fd);
    } finally {
      closeSync(fd);
    }
    if (immutable) linkSync(stage, path);
    else {
      renameSync(stage, path);
      renamed = true;
    }
  } finally {
    if (!renamed) unlinkSync(stage);
  }
}

function collect(runtime, request, manifest, load) {
  const objects = new Map();
  let total = 0;
  function get({ sha256, length }, limit = blobLimit) {
    fixedHex(sha256, 32);
    uint(length, limit);
    let bytes = objects.get(sha256);
    if (!bytes) {
      total += length;
      if (total > bundleLimit) throw Error('graph bundle too large');
      bytes = load(sha256, length);
      objects.set(sha256, bytes);
    }
    assert.equal(bytes.length, length);
    return bytes;
  }

  const bundle = JSON.parse(get(manifest, limits.metadata));
  assert.equal(bundle.runtime.sha256, runtime);
  assert.equal(bundle.request.sha256, request);
  get(bundle.runtime, limits.metadata);
  const { recipe } = decodeRecord('request', get(bundle.request, limits.metadata));

  function add(entry) {
    get(entry.request, limits.metadata);
    const image = decodeRecord('manifest', get(entry.image, limits.metadata));
    assert.equal(image.request, entry.request.sha256);
    assert.equal(image.runtime, runtime);
    get(image.ji);
    for (const chunk of image.chunks) get(chunk);
    for (const source of entry.sources) get(source);
    return { ...image, expectedManifest: entry.image.sha256 };
  }
  const image = add(bundle);
  assert(image.chunks.length > 0);
  const dependencies = image.required.filter(dep => dep.cache);
  assert.equal(bundle.version, dependencies.length ? 2 : 1);
  assert.equal(dependencies.length, bundle.dependency ? 1 : 0);
  let child;
  if (bundle.dependency) {
    assert.equal(bundle.dependency.image.sha256, dependencies[0].cache.manifest);
    child = add(bundle.dependency);
    assert.deepEqual(child.ji, dependencies[0].cache.ji);
    assert.deepEqual(child.providers, [dependencies[0].id]);
    assert(!child.required.some(dep => dep.cache));
  }
  return { objects, recipe, image, child };
}

export function objectStore(directory, signing, { byteLimit = 128 * MiB } = {}) {
  uint(byteLimit, 128 * MiB, 1);
  const blobs = join(directory, 'sha256');
  const indices = join(directory, 'index');
  const generations = join(directory, 'generations');
  const sizes = new Map();
  let used = 0;
  for (const path of [blobs, indices, generations]) {
    mkdirSync(path, { recursive: true, mode: 0o700 });
    for (const name of readdirSync(path)) {
      if (temporary.test(name)) unlinkSync(join(path, name));
      else if (path === blobs) {
        fixedHex(name, 32);
        const { size } = checkedFile(lstatSync(join(path, name)), blobLimit);
        sizes.set(name, size);
        used += size;
      }
    }
  }
  if (used > byteLimit || sizes.size > maxObjects) throw Error('object store quota exceeded');
  syncDirectory(directory);

  function readIndex(directory, name) {
    let bytes;
    try {
      bytes = boundedRead(join(directory, name), indexLimit);
    } catch (error) {
      if (error.code === 'ENOENT') return;
      throw error;
    }
    const record = JSON.parse(bytes);
    if (record.runtime + '-' + record.request !== name || !signing.authenticate(record))
      throw Error('invalid stored index signature');
    return record;
  }

  const generationNames = new Set(readdirSync(generations));
  for (const name of readdirSync(indices)) {
    if (!generationNames.has(name)) throw Error('missing trusted generation');
  }
  for (const name of generationNames) {
    if (!indexName.test(name)) throw Error('invalid generation file name');
    const floor = readIndex(generations, name);
    const active = readIndex(indices, name);
    if (active && (active.generation > floor.generation ||
        (active.generation === floor.generation && active.signature !== floor.signature)))
      throw Error('index disagrees with trusted generation');
    collect(floor.runtime, floor.request, floor.manifest,
      (digest, length) => readBlob(join(blobs, digest), digest, length));
    if (active?.signature !== floor.signature)
      install(indices, name, JSON.stringify(floor), false);
  }
  syncDirectory(indices);

  function current(runtime, request) {
    const name = fixedHex(runtime, 32) + '-' + fixedHex(request, 32);
    const floor = readIndex(generations, name);
    const record = readIndex(indices, name);
    if (record?.signature !== floor?.signature) throw Error('index disagrees with trusted generation');
    return record;
  }

  return {
    index(runtime, request) {
      const record = current(runtime, request);
      if (record) return signing.issue(record);
    },
    read(digest) {
      fixedHex(digest, 32);
      if (sizes.has(digest)) return readBlob(join(blobs, digest), digest, sizes.get(digest));
    },
    publish(runtime, request, { receipt, dir }, { advance = false } = {}) {
      const previous = current(runtime, request);
      assert.equal(receipt.image.expectedRuntime, runtime);
      assert.equal(receipt.image.expectedRequest, request);
      const manifest = receipt.bundle;
      const { objects, recipe, image, child } = collect(runtime, request, manifest,
        (digest, length) => readBlob(join(dir, 'blobs', digest), digest, length));
      assert.equal(image.expectedManifest, receipt.image.expectedManifest);
      requireReplay(receipt.replay, replayBinding(recipe, manifest, image, child));
      if (previous && !advance) return signing.issue(previous);
      const missing = [];
      let added = 0;
      for (const [digest, bytes] of objects) {
        if (sizes.has(digest)) readBlob(join(blobs, digest), digest, sizes.get(digest));
        else {
          added += bytes.length;
          missing.push([digest, bytes]);
        }
      }
      if (added > byteLimit - used || missing.length > maxObjects - sizes.size)
        throw Error('object store quota exceeded');
      for (const [digest, bytes] of missing) {
        install(blobs, digest, bytes, true);
        sizes.set(digest, bytes.length);
        used += bytes.length;
      }
      syncDirectory(blobs);
      if (previous?.manifest.sha256 === manifest.sha256) return signing.issue(previous);

      const record = signing.issue({ runtime, request, generation: (previous?.generation ?? 0) + 1, manifest });
      const name = runtime + '-' + request;
      const bytes = JSON.stringify(record);
      install(generations, name, bytes, false);
      syncDirectory(generations);
      install(indices, name, bytes, false);
      syncDirectory(indices);
      return record;
    },
  };
}
