// This file is a part of Julia. License is MIT: https://julialang.org/license

import { fixedHex, limits, uint, utf8 } from './pkgimage-wire.mjs';

export const indexType = 'application/vnd.julia.pkgimage-index.v1+json';
export const blobType = 'application/octet-stream';
export const indexLimit = 2048;

export function indexBytes({ version, runtime, request, generation, expires, keyId, manifest }) {
  if (version !== 1) throw Error('unsupported index version');
  return utf8('julia-wasi-package-image-index-v1\n' + JSON.stringify([
    version, fixedHex(runtime, 32), fixedHex(request, 32),
    uint(generation, Number.MAX_SAFE_INTEGER, 1), uint(expires, Number.MAX_SAFE_INTEGER, 1),
    fixedHex(keyId, 32), fixedHex(manifest.sha256, 32), uint(manifest.length, limits.metadata, 1),
  ]));
}
