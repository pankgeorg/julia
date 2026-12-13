// This file is a part of Julia. License is MIT: https://julialang.org/license

import { builder } from './builder.mjs';
import { registry } from './registry.mjs';
import { releaseFor } from './release.mjs';

const [mode, prefix, releaseFile, scratch, ...args] = process.argv.slice(2);
if (!scratch || !['catalog', 'prewarm', 'demand'].includes(mode))
  throw Error('usage: cli.mjs catalog|prewarm|demand PREFIX RELEASE STORE [preset ... | JSON ...]');
const queue = builder({ prefix, releaseFile, scratch });
const { runtime, compiler, llvm, recipe } = releaseFor(releaseFile);
const get = (name, version = '0.1.0') => registry.find(p => p.name === name && p.version === version);
const request = (root, ...deps) => ({ runtime, profile: 'default', package: root.uuid,
  packages: [root, ...deps].map(({ uuid, tree }) => ({ uuid, tree })) });
const presets = {
  leaf: request(get('PCLeaf')),
  original: request(get('WorldPkg'), get('WorldDep')),
  changed: request(get('WorldPkg'), get('WorldDep', '0.1.1')),
  extension: request(get('WorldPkg'), get('WorldDep'), get('PCWeak')),
};
if (mode === 'catalog') {
  console.log(JSON.stringify({ runtime, compiler, llvm, recipe, presets }));
} else {
  if (!args.length || args.length > 16) throw Error('expected one to sixteen jobs');
  const jobs = args.map(arg => {
    if (mode === 'demand' && Buffer.byteLength(arg) <= 4096) return JSON.parse(arg);
    if (mode === 'prewarm' && Object.hasOwn(presets, arg)) return presets[arg];
    throw Error('invalid job');
  });
  jobs.forEach(queue.plan);
  const completed = await Promise.allSettled(jobs.map(queue.submit));
  const failed = completed.find(job => job.status === 'rejected');
  if (failed) throw failed.reason;
  const results = completed.map(job => job.value);
  console.log(JSON.stringify({ results, stats: queue.stats }));
}
