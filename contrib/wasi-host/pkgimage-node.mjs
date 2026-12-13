// This file is a part of Julia. License is MIT: https://julialang.org/license

import { createHash } from 'node:crypto';
import { closeSync, constants, fstatSync, openSync, readSync } from 'node:fs';
import { join } from 'node:path';
import { decodeRecord, limits } from './pkgimage-format.mjs';
import { requireImage } from './pkgimage-wire.mjs';
import { packageImageSync } from './pkgimage-load.mjs';

const hash = bytes => createHash('sha256').update(bytes).digest('hex');

function read(file, limit) {
  const fd = openSync(file, constants.O_RDONLY | constants.O_NONBLOCK);
  try {
    const stat = fstatSync(fd);
    requireImage(stat.isFile() && stat.size <= limit, 'LIMIT', 'invalid package image file');
    const data = Buffer.alloc(stat.size);
    for (let offset = 0; offset < data.length;) {
      const n = readSync(fd, data, offset, data.length - offset);
      requireImage(n > 0, 'LENGTH', 'short package image file');
      offset += n;
    }
    return data;
  } finally {
    closeSync(fd);
  }
}

// Bind admissions to one boot without retaining the module bytes or
// reusing a digest across different instantiations of a mutable buffer.
export function localPackageImages(code) {
  const boot = { length: code.length, sha256: hash(code) };
  return option => admit(boot, option);
}

export function localPackageLookup(admitImage, option, onError) {
  let lookup;
  return (...args) => {
    if (lookup === undefined) {
      try {
        lookup = admitImage(option);
      } catch (error) {
        lookup = null;
        onError?.(error);
      }
    }
    return lookup ? lookup(...args) : 0;
  };
}

function admit(boot, option) {
  requireImage(/^[0-9a-f]{64}:.+\.ji$/.test(option), 'SCHEMA', 'expected SHA256:CACHE.ji');
  const cache = option.slice(65);
  const sidecar = (name, cap = limits.metadata) => read(join(cache + '.wasm', name), cap);
  const receipt = sidecar('receipt.json');
  requireImage(hash(receipt) === option.slice(0, 64), 'HASH', 'untrusted receipt');
  const { expectedRuntime, expectedRequest, expectedManifest } = JSON.parse(receipt);
  const runtimeRecord = sidecar('runtime.bin');
  requireImage(hash(runtimeRecord) === expectedRuntime, 'RUNTIME', 'wrong runtime record');
  const runtime = decodeRecord('runtime', runtimeRecord);
  // A monolith's complete digest covers both code and all active data segments.
  requireImage(!runtime.split && runtime.code.length === boot.length && runtime.code.sha256 === boot.sha256,
    'RUNTIME', 'wrong boot module');
  const manifestRecord = sidecar('manifest.bin');
  requireImage(hash(manifestRecord) === expectedManifest, 'HASH', 'wrong manifest');
  const m = decodeRecord('manifest', manifestRecord);
  const requestRecord = sidecar('request.bin');
  const ji = read(cache, limits.ji);
  const chunks = m.chunks.map(({ length }, i) => sidecar('chunk-' + i + '.bin', length));
  return packageImageSync({ runtimeRecord, requestRecord, manifestRecord, ji, chunks,
    expectedRuntime, expectedRequest, expectedManifest }, hash);
}
