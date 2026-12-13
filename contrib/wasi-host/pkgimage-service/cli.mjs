// This file is a part of Julia. License is MIT: https://julialang.org/license

import { createPrivateKey } from 'node:crypto';
import { readFileSync as read, statSync } from 'node:fs';
import { builder } from '../pkgimage-builder/builder.mjs';
import { releaseFor } from '../pkgimage-builder/release.mjs';
import { uint } from '../pkgimage-wire.mjs';
import { signer } from './index.mjs';
import { bodyLimit, packageImageService } from './service.mjs';
import { objectStore } from './store.mjs';

const [mode, prefix, releaseFile, scratch, objects, keyFile, arg, ...extra] = process.argv.slice(2);
if (!arg || extra.length || !['serve', 'publish'].includes(mode))
  throw Error('usage: cli.mjs serve|publish PREFIX RELEASE WORKER_STORE OBJECT_STORE KEY PORT|REQUEST_FILE');

const keyInfo = statSync(keyFile);
if (!keyInfo.isFile() || (keyInfo.mode & 0o077) || keyInfo.size > 4096)
  throw Error('expected a private Ed25519 PEM file');
const signing = signer(createPrivateKey(read(keyFile)));
const release = releaseFor(releaseFile);
const queue = builder({ prefix, releaseFile, scratch });
const store = objectStore(objects, signing);
const service = packageImageService({ release, queue, store, reportFailure: message => console.error(message) });
if (mode === 'publish') {
  if (!statSync(arg).isFile() || statSync(arg).size > bodyLimit) throw Error('invalid request file');
  const record = await service.prewarm(JSON.parse(read(arg)));
  console.log(JSON.stringify(record));
} else {
  console.log(await service.listen(uint(Number(arg), 65535)));
  for (const signal of ['SIGINT', 'SIGTERM']) process.once(signal, () => {
    service.close().catch(error => {
      console.error(error.message);
      process.exitCode = 1;
    });
  });
}
