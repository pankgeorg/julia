// This file is a part of Julia. License is MIT: https://julialang.org/license

import { createHash } from 'node:crypto';
import { closeSync, fstatSync, openSync, readFileSync, readSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { IMAGE_MANIFEST_SUFFIX, imageManifest, imageChunks, manifestIdentityBytes, checkImageIdentity,
  checkImageSize, checkImageHash } from './image-data.mjs';

const sha256 = (bytes) => createHash('sha256').update(bytes).digest('hex');

export function nodeImageData(moduleFile, verify = true) {
  const manifestFile = moduleFile + IMAGE_MANIFEST_SUFFIX;
  let text;
  try { text = readFileSync(manifestFile, 'utf8'); } catch (error) {
    if (error.code === 'ENOENT') return null;
    throw error;
  }
  const manifest = imageManifest(text, manifestFile);
  return {
    checkCode(bytes, marker) {
      checkImageIdentity(marker, sha256(manifestIdentityBytes(manifest)));
      checkImageSize(moduleFile, bytes.length, manifest.code.size);
      if (verify) checkImageHash(moduleFile, sha256(bytes), manifest.code.sha256);
    },
    initialize(instance) {
      for (const { chunk, views } of imageChunks(manifest, instance)) {
        const path = join(dirname(moduleFile), chunk.name);
        const fd = openSync(path, 'r');
        try {
          checkImageSize(path, fstatSync(fd).size, chunk.size);
          const digest = verify ? createHash('sha256') : null;
          let total = 0;
          for (const view of views) {
            for (let at = 0; at < view.length;) {
              const count = readSync(fd, view, at, Math.min(view.length - at, 16 * 1024 * 1024), null);
              if (!count) throw new Error(`${path}: short read at byte ${total}`);
              digest?.update(view.subarray(at, at + count));
              at += count;
              total += count;
            }
          }
          checkImageSize(path, fstatSync(fd).size, chunk.size);
          if (verify) checkImageHash(path, digest.digest('hex'), chunk.sha256);
        } finally {
          closeSync(fd);
        }
      }
    },
  };
}
