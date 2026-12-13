// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { localPackageImages, localPackageLookup } from '../../pkgimage-node.mjs';

const [exe, ...options] = process.argv.slice(2);
const code = readFileSync(exe + '.wasm');
const start = performance.now();
const admit = localPackageImages(code);
const bootHash = performance.now() - start;
console.log(JSON.stringify({ bootBytes: code.length, bootHash }));
for (const option of options) {
  const ms = [];
  for (let i = 0; i < 9; i++) {
    const t = performance.now();
    const lookup = admit(option);
    ms.push(performance.now() - t);
    assert.equal(typeof lookup, 'function');
  }
  console.log(JSON.stringify({ cache: option.slice(65), ms, median: ms.toSorted((a, b) => a - b)[4] }));

  let reads = 0;
  const lookup = localPackageLookup(key => { reads++; return admit(key); }, option);
  assert.equal(reads, 0);
  for (let i = 0; i < 2; i++) assert.equal(lookup(null, 0, 0, 0, 0, 0n), 0);
  assert.equal(reads, 1);
  const wrong = (option[0] === '0' ? '1' : '0') + option.slice(1);
  assert.throws(() => admit(wrong), /untrusted receipt/);
  let errors = 0;
  const miss = localPackageLookup(admit, wrong, () => { errors++; });
  assert.equal(miss(), 0);
  assert.equal(miss(), 0);
  assert.equal(errors, 1);
}
