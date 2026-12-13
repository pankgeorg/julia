// This file is a part of Julia. License is MIT: https://julialang.org/license

import { writeFileSync, readFileSync, globSync } from 'node:fs';
import { resolve } from 'node:path';
import { execFileSync } from 'node:child_process';
import { recover, worker } from './process.mjs';
import { directory, inputs } from './inputs.mjs';
import { registry } from './registry.mjs';
import { releaseFor } from './release.mjs';

const [prefix, build, scratch] = process.argv.slice(2).map(p => resolve(p));
recover(scratch);
const exe = prefix + '/bin/julia';
const root = registry.find(p => p.name === 'WorldDep');
const job = inputs({ graph: [{ ...root, deps: [], weakDeps: [], extensions: [] }], root, key: 'prepare' });
const { ji, modules } = await worker({ scratch, wasm: exe + '.wasm' }, { ...job, mode: 'prepare' });
writeFileSync(scratch + '/modules.txt', modules);
writeFileSync(scratch + '/probe.ji', ji);
const file = scratch + '/release.json';
const info = JSON.parse(execFileSync('python3', [resolve(import.meta.dirname, '../test/guest-pkgimage-emit/inputs.py'),
  exe, build, 'probe.ji', directory(root)], { cwd: scratch }));
const dir = prefix + '/share/julia/stdlib/v1.14';
info.stdlib = globSync('*/Project.toml', { cwd: dir }).sort().map(path => [path, readFileSync(dir + '/' + path, 'utf8')]);
writeFileSync(file, JSON.stringify(info));
console.log('runtime', releaseFor(file).runtime);
