// This file is a part of Julia. License is MIT: https://julialang.org/license

// Checks when fd_read, sock_recv and poll_oneoff suspend (t14-suspend):
//
//   node suspend-driver.mjs HOSTDIR t14-suspend.wasm FIFO 0<> FIFO
//
// Standard input is the FIFO, which the driver feeds slowly while main (a
// suspendable entry) waits for each line. Then it calls the exports plainly
// and through WebAssembly.promising, counting the host's suspensions. Exit
// status 0 if every check holds.

import { readFileSync, openSync, writeSync, closeSync } from 'node:fs';
import { pathToFileURL } from 'node:url';
import process from 'node:process';

const [hostDir, file, fifo] = process.argv.slice(2);
const { instantiate } = await import(pathToFileURL(`${hostDir}/run.mjs`).href);
const problems = [];
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

const inst = instantiate(readFileSync(file), { args: [file, 'main'], env: { ...process.env, PWD: process.cwd() } });
const { kernel } = inst;
const x = inst.instance.exports;

// main waits three times for input and once for a clock.
const feeder = (async () => {
  const fd = openSync(fifo, 'w');
  for (const line of ['one\n', 'two\n', 'three\n']) {
    await sleep(150);
    writeSync(fd, line);
  }
  closeSync(fd);
})();
const before = kernel.resumes;
await WebAssembly.promising(x._start)();
await feeder;
const waits = kernel.resumes - before;
if (waits < 4) problems.push(`main resumed ${waits} times, expected at least 4`);
else console.log(`ok main suspended ${waits} times`);

// Calls that need not wait: no suspension from either kind of entry.
const ready = [['read_ready', 1], ['recv_ready', 1], ['poll_ready', 1], ['poll_timeout', 0]];
for (const [name, want] of ready) {
  for (const kind of ['plain', 'promising']) {
    const r0 = kernel.resumes;
    let got;
    try {
      got = kind === 'plain' ? x[name]() : await WebAssembly.promising(x[name])();
    } catch (e) { got = `${e.name}: ${e.message}`; }
    if (got !== want) problems.push(`${name} (${kind}) returned ${got}, expected ${want}`);
    else if (kernel.resumes !== r0) problems.push(`${name} (${kind}) suspended`);
    else console.log(`ok ${name} (${kind}) did not suspend`);
  }
}

// A wait for a clock alone: suspends from a promising entry, sleeps
// synchronously from a plain one.
{
  const r0 = kernel.resumes;
  const ms = await WebAssembly.promising(x.sleep_ms)(30);
  if (ms < 30 || kernel.resumes !== r0 + 1) problems.push(`sleep_ms (promising): ${ms} ms, ${kernel.resumes - r0} suspensions`);
  else console.log('ok sleep_ms (promising) suspended once');
  const r1 = kernel.resumes;
  let slept;
  try { slept = x.sleep_ms(30); } catch (e) { slept = `${e.name}: ${e.message}`; }
  if (!(slept >= 30) || kernel.resumes !== r1) problems.push(`sleep_ms (plain): ${slept}`);
  else console.log('ok sleep_ms (plain) slept without suspending');
}

// Calls that must wait for input fail where the caller cannot be suspended.
for (const name of ['read_empty', 'poll_empty']) {
  let got;
  try { got = x[name](); } catch (e) { got = e.name; }
  if (got !== 'SuspendError') problems.push(`${name} (plain) gave ${got}, expected SuspendError`);
  else console.log(`ok ${name} (plain) fails with SuspendError`);
}
// Those waits are dropped: input that comes later is the next read's.
{
  x.feed();
  await sleep(50);
  let got;
  try { got = x.read_empty(); } catch (e) { got = e.name; }
  if (got !== 1 || kernel.reading.size !== 0) problems.push(`after SuspendError: read ${got}, ${kernel.reading.size} reads still waiting`);
  else console.log('ok a wait that failed with SuspendError takes nothing afterwards');
}

// Two executions: A waits in fd_read; B moves the stack pointer and
// sleeps; A's read completes while B is suspended.
{
  const a = WebAssembly.promising(x.sp_read)();
  await sleep(50);
  const b = WebAssembly.promising(x.sp_sleep)(300);
  await sleep(50);
  x.feed();
  const [ra, rb] = await Promise.all([a, b]);
  if (ra !== 1 || rb !== 1) problems.push(`stack pointer after a preview1 wait: A ${ra}, B ${rb}`);
  else console.log('ok each execution has its own stack pointer after a preview1 wait');
}

// Two executions: A blocks in a loop poll; B yields and asks for events
// while a wake and a resolution complete for A's loop.
{
  const a = WebAssembly.promising(x.loop_main)();
  await sleep(50);
  const b = WebAssembly.promising(x.yield_loop)(400);
  const [ra, rb] = await Promise.all([a, b]);
  if (ra !== 1 || rb !== 0) problems.push(`loop events: A saw both ${ra}, B took ${rb}`);
  else console.log('ok a blocked loop poll keeps its events while another execution yields');
}

for (const p of problems) process.stderr.write(`suspend-driver: ${p}\n`);
await inst.sys.drainOutput();
inst.dispose();
process.exitCode = problems.length === 0 ? 0 : 1;
