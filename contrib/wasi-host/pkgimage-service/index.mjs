// This file is a part of Julia. License is MIT: https://julialang.org/license

import { createPublicKey, sign, verify } from 'node:crypto';
import { blob } from '../pkgimage-emit.mjs';
import { fixedHex, limits, uint, utf8 } from '../pkgimage-wire.mjs';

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

export function signer(privateKey) {
  if (privateKey.type !== 'private' || privateKey.asymmetricKeyType !== 'ed25519')
    throw Error('expected an Ed25519 signing key');
  const publicKey = createPublicKey(privateKey);
  const spki = publicKey.export({ type: 'spki', format: 'der' });
  const keyId = blob(spki).sha256;
  return {
    keyId, spki,
    issue({ runtime, request, generation, manifest }, expires = Math.floor(Date.now() / 1000) + 300) {
      const { sha256, length } = manifest;
      const body = { version: 1, runtime, request, generation, expires, keyId, manifest: { sha256, length } };
      return { ...body, signature: sign(null, indexBytes(body), privateKey).toString('hex') };
    },
    authenticate(index) {
      return index.keyId === keyId && verify(null, indexBytes(index), publicKey,
        Buffer.from(fixedHex(index.signature, 64), 'hex'));
    },
  };
}
