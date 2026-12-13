// This file is a part of Julia. License is MIT: https://julialang.org/license

import { readFileSync, writeFileSync } from 'node:fs';
import { encodeRecord, readJiHeader } from '../../pkgimage-format.mjs';
import { hash, leafProfile } from '../../pkgimage-emit.mjs';
import { symbols } from './symbols.mjs';

const [cache, out] = process.argv.slice(2);
const { release, request, tree, source } = JSON.parse(readFileSync(out + '.json'));
release.symbols = symbols(release.target.pointerBits);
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
