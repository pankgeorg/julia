// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { readFileSync as read } from 'node:fs';
import { join } from 'node:path';
import { setTimeout as sleep } from 'node:timers/promises';
import { Kernel, Memory } from '../../kernel.mjs';
import { demandImages, fetchImage, verifyIndex } from '../../pkgimage-fetch.mjs';
import { nodeImageStore } from '../../pkgimage-fetch-node.mjs';
import { blob } from '../../pkgimage-emit.mjs';
import { indexType } from '../../pkgimage-index.mjs';
import { readyRace, requestBytes } from './ready.mjs';

export async function vectors(directory) {
  const json = name => JSON.parse(read(join(directory, name + '.json')));
  const { runtime, request, minimumGeneration, verifyAt, publicKeySpki } = json('verification');
  const check = (name, floor = minimumGeneration) =>
    verifyIndex(json(name), publicKeySpki, runtime, request, floor, verifyAt);
  await check('good');
  await assert.rejects(check('wrong-key'), /signature|identity/);
  await assert.rejects(check('expired'), /expired/);
  await assert.rejects(check('good', minimumGeneration + 1), /old generation/);
  console.log('PASS signed service vectors');
}

export async function protocol(directory, config, boot, index, signing) {
  const input = config.catalog.presets.original;
  const store = nodeImageStore(directory);
  const controller = new AbortController();
  const signed = body => new Response(JSON.stringify(body), { headers: { 'content-type': indexType } });
  const image = (fetchAsset, offline = false) => fetchImage(config, input, offline,
    { ...store, boot, fetchAsset }, controller.signal);
  const bad = { ...index, signature: '00'.repeat(64) };
  await assert.rejects(image(() => signed(bad)), /signature/);
  await assert.rejects(image(() => signed(signing.issue(index, 1))), /expired/);
  await assert.rejects(image(() => signed(signing.issue({ ...index, request: 'f'.repeat(64) }))), /identity/);
  await assert.rejects(image(() => new Response('<html>')), /media type/);
  await assert.rejects(image(() => new Response(' '.repeat(2049), { headers: { 'content-type': indexType } })),
    /oversize/);
  const mutate = action => async (url, opts) => {
    assert.equal(opts.credentials, 'omit');
    assert.equal(opts.redirect, 'error');
    assert.equal(opts.cache, 'no-store');
    if (url.pathname.includes('/index/')) return signed(index);
    const response = await fetch(url, opts);
    const bytes = new Uint8Array(await response.arrayBuffer());
    return new Response(action(bytes), { headers: response.headers });
  };
  await assert.rejects(image(mutate(bytes => bytes.slice(0, -1))), /short/);
  await assert.rejects(image(mutate(bytes => { bytes[0] ^= 1; return bytes; })), /wrong package image blob/);
  await assert.rejects(image(url => url.pathname.includes('/index/') ? signed(index) :
    new Response('<html>', { headers: { 'content-type': 'text/html' } })), /wrong media type/);
  await assert.rejects(image(mutate(bytes => bytes), true), /no complete local bundle/);
  const save = store.storage.publish;
  store.storage.publish = (cache, pin, assets) => {
    const broken = new Map(assets);
    broken.set('invalid', () => {});
    return save(cache, pin, broken, controller.signal, false);
  };
  await assert.rejects(image(mutate(bytes => bytes)), /bind|parameter|type/i);
  store.storage.publish = save;
  assert.equal(store.storage.match(store.storage.receipt(index.manifest.sha256)), undefined);
  assert.equal(store.storage.match(index.manifest.sha256), undefined);
  await assert.rejects(image(undefined, true), /no complete local bundle/);
  const { bundle } = await image(mutate(bytes => bytes));
  assert.equal(bundle.caches().length, 2);
  await image(undefined, true);
  store.storage.delete(index.manifest.sha256);
  await assert.rejects(image(undefined, true), /no complete local bundle/);
  const wrong = Buffer.from(JSON.stringify({ version: 1, runtime: { sha256: index.runtime },
    request: { sha256: 'f'.repeat(64) } }));
  const changed = { ...index, manifest: blob(wrong) };
  await assert.rejects(image(() => signed(signing.issue(changed))), /generation conflict/);
  const higher = signing.issue({ ...changed, generation: index.generation + 1 });
  await assert.rejects(image(url => url.pathname.includes('/index/') ? signed(higher) :
    new Response(wrong, { headers: { 'content-type': 'application/octet-stream' } })), /wrong bundle graph/);
  store.close();
  const reopened = nodeImageStore(directory);
  try {
    await assert.rejects(fetchImage(config, input, false, { ...reopened, boot, fetchAsset: () => signed(index) },
      controller.signal), /generation rollback/);
  } finally { reopened.close(); }
  console.log('PASS equal generation conflict, wrong signed graph, durable floor after incomplete download');
  console.log('PASS index identity, expiry, signature, HTML, size, truncation, corruption, torn transaction and offline recheck');

  const kernel = new Kernel();
  const memory = new WebAssembly.Memory({ initial: 1 });
  const mem = new Memory(false, () => memory);
  const request = requestBytes(input);
  mem.bytes(0, request.length).set(request);
  let count = 0, aborted = false;
  const lookup = demandImages({ ...config, timeout: 5000 }, {
    boot, fetchAsset(url, { signal }) {
      ++count;
      return new Promise((resolve, reject) => {
        signal.addEventListener('abort', () => { aborted = true; reject(signal.reason); });
      });
    },
  });
  const submit = () => lookup.io(kernel, mem, 0, request.length, 0, 0) - 2;
  const a = submit(), b = submit();
  assert(a >= 0 && b > a);
  for (let i = 0; i < 50 && !count; i++) await sleep(10);
  assert.equal(count, 1);
  kernel.close(a);
  assert.equal(aborted, false);
  kernel.close(b);
  assert(aborted);
  console.log('PASS shared flight cancellation');
}

export async function readyNode(directory, config, boot, old, higher) {
  const stores = [];
  let mounts = 0;
  try {
    await readyRace(config.catalog.presets.original, old, higher, options => {
      const store = nodeImageStore(directory);
      stores.push(store);
      return demandImages(config, { ...store, ...options, boot, mount() { ++mounts; return '/test'; } });
    });
    assert.equal(mounts, 0);
    console.log('PASS ready descriptor rejected after concurrent floor advance');
  } finally {
    for (const store of stores) store.close();
  }
}
