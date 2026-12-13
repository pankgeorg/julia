// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { mkdirSync, readFileSync, readdirSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';
import { builder } from './builder.mjs';
import { registry } from './registry.mjs';
import { releaseFor } from './release.mjs';
import { canonical } from './graph.mjs';
import { offline } from './sandbox.mjs';

const [prefix, releaseFile, scratch] = process.argv.slice(2);
mkdirSync(scratch, { mode: 0o700 });
const release = releaseFor(releaseFile);
const [dep, , pkg] = registry;
const request = (...nodes) => ({ runtime: release.runtime, profile: 'default', package: nodes[0].uuid,
  packages: nodes.map(({ uuid, tree }) => ({ uuid, tree })) });
const original = request(pkg, dep);
const parent = (await canonical(release, original)).key;
const child = (await canonical(release, request(dep))).key;

function proc(pid, file) {
  try { return readFileSync(`/proc/${pid}/${file}`, 'utf8').trim(); }
  catch (error) {
    if (error.code === 'ENOENT' || error.code === 'ESRCH') return '';
    throw error;
  }
}
function descendants(pid) {
  return proc(pid, `task/${pid}/children`).split(' ').filter(Boolean)
    .flatMap(p => [p, ...descendants(p)]);
}
async function waitFor(check, ms) {
  const end = performance.now() + ms;
  while (!check()) {
    assert.ok(performance.now() < end, 'timeout waiting for ' + check);
    await delay(25);
  }
}

const coordinator = spawn(process.execPath, [join(import.meta.dirname, 'cli.mjs'),
  'prewarm', prefix, releaseFile, scratch, 'original'], { env: offline, stdio: 'inherit' });
const exited = once(coordinator, 'exit');
const contents = () => readdirSync(scratch);
let pids, abandoned;
try {
  await waitFor(() => {
    assert.equal(coordinator.exitCode, null, 'coordinator exited before interruption');
    abandoned = contents().find(name => name.startsWith(`.stage-${parent}-${coordinator.pid}-`));
    if (!abandoned || !contents().includes(child)) return false;
    pids = descendants(coordinator.pid);
    return pids.some(p => proc(p, 'cmdline').startsWith('/node\0'));
  }, 270000);
  await delay(500);
  assert.ok(pids.some(p => proc(p, 'cmdline').startsWith('/node\0')));
  assert.ok(contents().includes(abandoned));
} finally {
  coordinator.kill('SIGKILL');
}
assert.deepEqual(await exited, [null, 'SIGKILL']);
await waitFor(() => pids.every(p => !proc(p, 'comm') || proc(p, 'stat').includes(') Z ')), 5000);
console.log('SIGKILL', coordinator.pid, 'stopped descendants', pids, 'during', abandoned);
const receipt = () => readFileSync(join(scratch, child, 'receipt.json'), 'utf8');
const before = receipt();
writeFileSync(join(scratch, abandoned, 'receipt.json'), 'partial');
const options = { prefix, releaseFile, scratch };
const failed = builder({ ...options, timeout: 1 });
assert.deepEqual(contents(), [child]);
await assert.rejects(failed.submit(original), /worker timeout/);
assert.deepEqual(contents(), [child]);
assert.deepEqual(failed.stats, { builds: ['WorldPkg'], hits: 1, joined: 0 });
const queue = builder(options);
const result = await queue.submit(original);
assert.deepEqual(queue.stats, failed.stats);
assert.deepEqual(contents().sort(), [child, parent].sort());
assert.equal(receipt(), before);
assert.deepEqual(result.receipt.dependency, JSON.parse(before).image);
console.log('abandoned stage removed, parent timeout clean, retry reused child', queue.stats);
