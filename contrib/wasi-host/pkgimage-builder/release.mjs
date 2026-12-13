// This file is a part of Julia. License is MIT: https://julialang.org/license

import { readFileSync as read } from 'node:fs';
import { join } from 'node:path';
import { encodeRecord } from '../pkgimage-format.mjs';
import { hash } from '../pkgimage-emit.mjs';
import { symbols } from '../test/guest-pkgimage-emit/symbols.mjs';
import { workerFiles } from './sandbox.mjs';

export const recipeFiles = [
  ...workerFiles,
  'pkgimage-graph.mjs', 'pkgimage-registry.mjs',
  'pkgimage-builder/builder.mjs', 'pkgimage-builder/cli.mjs', 'pkgimage-builder/graph.mjs',
  'pkgimage-builder/inputs.mjs', 'pkgimage-builder/prepare.mjs', 'pkgimage-builder/process.mjs',
  'pkgimage-builder/registry.mjs', 'pkgimage-builder/release.mjs', 'pkgimage-builder/replay-evidence.mjs',
  'test/guest-pkgimage-emit/symbols.mjs', 'test/guest-pkgimage-emit/inputs.py', '../wasm-split-data.py',
].sort();

export function recipeFor(stdlib) {
  const scripts = recipeFiles.map(file => [file, hash(read(join(import.meta.dirname, '..', file)))]);
  return hash(JSON.stringify(['WASI package image builder v2', process.version, stdlib, scripts]));
}

export function releaseFor(file) {
  const { release, request, stdlib } = JSON.parse(read(file));
  release.symbols = symbols(release.target.pointerBits);
  if (release.variant !== 'jit' || release.split) throw Error('unsupported boot');
  const runtimeRecord = encodeRecord('runtime', release);
  const { compiler, llvm } = request;
  return { stdlib, runtimeRecord, runtime: hash(runtimeRecord), compiler, llvm, recipe: recipeFor(stdlib) };
}
