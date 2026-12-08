// This file is a part of Julia. License is MIT: https://julialang.org/license

// Runs t11-teardown and checks that disposing the instance leaves nothing:
//
//   node teardown-driver.mjs HOSTDIR t11-teardown.wasm exit|trap
//
// After the module ends (returning or trapping) and the instance is
// disposed, the child it started is gone, the detached child still runs
// (the driver then ends it), and Node has no active resource left, so the
// driver ends by itself; it never calls process.exit. Exit status 0 if all
// holds.

import { readFileSync } from 'node:fs';
import { pathToFileURL } from 'node:url';
import process from 'node:process';

const [hostDir, file, mode] = process.argv.slice(2);
const { instantiate } = await import(pathToFileURL(`${hostDir}/run.mjs`).href);
const { ExitStatus } = await import(pathToFileURL(`${hostDir}/kernel.mjs`).href);
const problems = [];

const inst = instantiate(readFileSync(file), { args: [file, mode], env: { ...process.env, PWD: process.cwd() } });
let ended;
try {
  await WebAssembly.promising(inst.instance.exports._start)();
  ended = 'returned';
} catch (e) {
  if (e instanceof ExitStatus) ended = `exited ${e.code}`;
  else if (e instanceof WebAssembly.RuntimeError) ended = 'trapped';
  else ended = `threw ${e}`;
}
const want = mode === 'trap' ? 'trapped' : 'returned';
if (ended !== want) problems.push(`the module ${ended}, expected: ${want}`);
await inst.sys.drainOutput();
inst.dispose();

const pid = (name) => Number(readFileSync(name, 'utf8'));
const alive = (p) => { try { process.kill(p, 0); return true; } catch { return false; } };
const child = pid('child.pid'), detached = pid('detached.pid');
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
for (let i = 0; i < 40 && alive(child); i++) await sleep(50);
if (alive(child)) problems.push(`child ${child} still runs`);
if (!alive(detached)) problems.push(`detached child ${detached} was ended`);
else process.kill(detached, 'SIGKILL');

setImmediate(() => {
  const left = process.getActiveResourcesInfo().filter((r) => r !== 'Immediate');
  if (left.length > 0) problems.push(`left at the host: ${left.join(', ')}`);
  for (const p of problems) process.stderr.write(`teardown-driver: ${mode}: ${p}\n`);
  if (problems.length === 0) console.log(`ok teardown after the module ${ended}`);
  process.exitCode = problems.length === 0 ? 0 : 1;
});
