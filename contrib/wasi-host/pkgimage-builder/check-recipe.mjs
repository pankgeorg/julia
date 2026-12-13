// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { appendFileSync, cpSync, mkdirSync, readFileSync, readdirSync, rmSync, writeFileSync } from 'node:fs';
import { join, resolve } from 'node:path';
import { pathToFileURL } from 'node:url';
import { recipeFiles, releaseFor } from './release.mjs';
import { canonical } from './graph.mjs';
import { offline } from './sandbox.mjs';

const [prefix, releaseFile, scratch] = process.argv.slice(2).map(p => resolve(p));
mkdirSync(scratch, { mode: 0o700 });
const host = join(scratch, 'copy/wasi-host');
const store = join(scratch, 'store');
const original = releaseFor(releaseFile);
for (const file of [...recipeFiles, 'test/guest-pkgimage-worlds/packages'])
  cpSync(join(import.meta.dirname, '..', file), join(host, file), { recursive: true });

function cli(mode, ...jobs) {
  return JSON.parse(execFileSync(process.execPath,
    [join(host, 'pkgimage-builder/cli.mjs'), mode, prefix, releaseFile, store, ...jobs], { env: offline }));
}
const catalog = cli('catalog');
assert.equal(catalog.recipe, original.recipe);
const input = catalog.presets.original;
const key = async release => (await canonical(release, input)).key;
const before = await key(original);
const first = cli('prewarm', 'original');
assert.equal(first.results[0].receipt.image.expectedRequest, before);
const { builder } = await import(pathToFileURL(join(host, 'pkgimage-builder/builder.mjs')));
const queue = builder({ prefix, releaseFile, scratch: store });
for (const name of ['memfs.mjs', 'instance.mjs', 'web.mjs', 'code-install.mjs', 'pkgimage-emit.mjs',
  'pkgimage-builder/builder.mjs', 'pkgimage-chunk.mjs']) {
  const file = join(host, name);
  const bytes = readFileSync(file);
  appendFileSync(file, '\n');
  assert.throws(() => queue.submit(input), /builder changed/);
  const changed = cli('catalog');
  assert.equal(changed.runtime, original.runtime);
  const after = await key(changed);
  assert.notEqual(after, before);
  console.log(name, '+1 byte', before, '->', after);
  if (name === 'pkgimage-chunk.mjs') {
    const rebuilt = cli('prewarm', 'original');
    assert.deepEqual(rebuilt.stats, { builds: ['WorldDep', 'WorldPkg'], hits: 0, joined: 0 });
    assert.equal(rebuilt.results[0].receipt.image.expectedRequest, after);
    assert.notEqual(rebuilt.results[0].receipt.dependency.expectedRequest,
      first.results[0].receipt.dependency.expectedRequest);
    console.log('rebuilt', rebuilt.stats);
  }
  writeFileSync(file, bytes);
}
assert.deepEqual((await queue.submit(input)).receipt, first.results[0].receipt);
assert.equal(queue.stats.hits, 2);
assert.equal(readdirSync(store).length, 4);
rmSync(join(scratch, 'copy'), { recursive: true });
console.log('restored recipe, two original hits');
