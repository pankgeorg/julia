// This file is a part of Julia. License is MIT: https://julialang.org/license

import { readFileSync, writeFileSync } from 'node:fs';
import { encodeRecord, readJiHeader } from '../../pkgimage-format.mjs';
import { hash, helper, leafProfile } from '../../pkgimage-emit.mjs';

const [cache, out] = process.argv.slice(2);
const { release, request, tree, source } = JSON.parse(readFileSync(out + '.json'));
const bits = release.target.pointerBits;
const word = bits === 64 ? 'j' : 'i';
release.symbols = [
  helper('__multi3', 'v' + word + 'jjjj'), helper('ijl_box_int' + bits, word + word),
  helper('ijl_get_pgcstack', word), helper('jl_wasm_safepoint_poll', 'v' + word),
  helper('jl_wasm_stack_check', 'v'),
];
const runtime = encodeRecord('runtime', release);
const { providers: [{ uuid, name }], flags, preferences } = readJiHeader(readFileSync(cache), release);
const graph = [{ uuid, name, kind: 'package', version: '0.1.0', tree, source,
  deps: [], weakDeps: [], extensions: [] }];
const profile = { ...leafProfile, ji: flags };
const k = { ...request, runtime: hash(runtime), package: uuid, graph, profile };
writeFileSync(out + '.runtime', runtime);
writeFileSync(out + '.request', encodeRecord('request', k));
writeFileSync(out + '.wrong', encodeRecord('request', { ...k, profile: { ...profile, codeFlags: 98 } }));
console.log(JSON.stringify({ tree, source, flags, preferences: hash(preferences), system: release.systemModules.length }));
