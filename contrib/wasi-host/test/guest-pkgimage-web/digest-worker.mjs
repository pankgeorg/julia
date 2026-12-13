// This file is a part of Julia. License is MIT: https://julialang.org/license

import '../../page-worker.mjs';

const runtimeSize = Number(new URL(import.meta.url).searchParams.get('runtimeSize'));
const digest = SubtleCrypto.prototype.digest;
SubtleCrypto.prototype.digest = function (algorithm, bytes) {
  if (bytes.byteLength === runtimeSize) throw new Error('injected boot digest failure');
  return digest.call(this, algorithm, bytes);
};
