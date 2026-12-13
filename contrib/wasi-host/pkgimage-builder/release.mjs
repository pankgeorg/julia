// This file is a part of Julia. License is MIT: https://julialang.org/license

import { readFileSync as read } from 'node:fs';
import { join } from 'node:path';
import { encodeRecord } from '../pkgimage-format.mjs';
import { hash } from '../pkgimage-emit.mjs';
import { symbols } from '../test/guest-pkgimage-emit/symbols.mjs';

export function releaseFor(file) {
  const { release, request, stdlib } = JSON.parse(read(file));
  release.symbols = symbols(release.target.pointerBits);
  if (release.variant !== 'jit' || release.split) throw Error('unsupported boot');
  const runtimeRecord = encodeRecord('runtime', release);
  const files = ['builder.mjs', 'cache.jl', 'worker.mjs', 'sources.mjs', 'inputs.mjs', 'graph.mjs', 'process.mjs', 'replay.jl',
    '../pkgimage-emit.mjs', '../pkgimage-format.mjs', '../pkgimage-load.mjs',
    '../test/guest-pkgimage-browser/witness.mjs'];
  const scripts = files.map(file => [file, hash(read(join(import.meta.dirname, file)))]);
  const recipe = hash(JSON.stringify(['WASI package image builder v1', stdlib, scripts]));
  const { compiler, llvm } = request;
  return { stdlib, runtimeRecord, runtime: hash(runtimeRecord), compiler, llvm, recipe };
}
