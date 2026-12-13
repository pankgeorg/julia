// This file is a part of Julia. License is MIT: https://julialang.org/license

import { createPublicKey, sign, verify } from 'node:crypto';
import { blob } from '../pkgimage-emit.mjs';
import { fixedHex } from '../pkgimage-wire.mjs';
import { indexBytes } from '../pkgimage-index.mjs';
export * from '../pkgimage-index.mjs';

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
