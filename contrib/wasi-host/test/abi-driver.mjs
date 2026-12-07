// This file is a part of Julia. License is MIT: https://julialang.org/license

// Runs t6-abi in one mode and checks the host interface from outside:
//
//   node abi-driver.mjs HOSTDIR t6-abi.wasm MODE
//
// HOSTDIR holds the host (run.mjs). Every call of the import `wait` is
// checked: it returns at most `capacity` events, writes nothing past them,
// and gives no readiness event token 0. Per mode the driver also:
//   nowait   calls the export poll_nowait from plain (not suspendable) calls
//            after main returned, 1 ms apart, past the host's former yield
//            interval
//   stack    while main waits, wakes it and moves __stack_pointer to the
//            value main had at its start
//   steal    starts the export steal_poll as a second execution
//   waiters  reports the host's registered waiters once main returned
// Exits 0 if the module and every check passed.

import { readFileSync } from 'node:fs';
import { pathToFileURL } from 'node:url';
import process from 'node:process';

const [hostDir, file, mode] = process.argv.slice(2);
const problems = [];
let memory = null;

const RealSuspending = WebAssembly.Suspending;
WebAssembly.Suspending = function (fn) {
  if (fn.name !== 'wait') return new RealSuspending(fn);
  return new RealSuspending((deadline, events, cap, ...rest) => {
    const p = typeof events === 'bigint' ? Number(BigInt.asUintN(64, events)) : events >>> 0;
    const c = typeof cap === 'bigint' ? Number(cap) : cap >>> 0;
    const end = p + 24 * c;
    const before = new Uint8Array(memory.buffer, end, 24).slice();
    const check = (n) => {
      if (typeof n !== 'number' || n < 0) return n;
      if (n > c) problems.push(`wait returned ${n} events for capacity ${c}`);
      const after = new Uint8Array(memory.buffer, end, 24);
      if (n <= c && after.some((b, i) => b !== before[i])) problems.push(`wait wrote past its capacity ${c}`);
      const dv = new DataView(memory.buffer);
      for (let i = 0; i < Math.min(n, c); i++) {
        if (dv.getUint32(p + 24 * i + 8, true) === 1 && dv.getBigUint64(p + 24 * i, true) === 0n)
          problems.push('readiness event with token 0');
      }
      return n;
    };
    const r = fn(deadline, events, cap, ...rest);
    return r instanceof Promise ? r.then(check) : check(r);
  });
};

const { instantiate } = await import(pathToFileURL(`${hostDir}/run.mjs`).href);
const { ExitStatus } = await import(pathToFileURL(`${hostDir}/kernel.mjs`).href);

const env = { ...process.env, PWD: process.cwd() };
const { instance, kernel, sys } = instantiate(readFileSync(file), { args: [file, mode], env });
const x = instance.exports;
memory = x.memory;
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

const limit = setTimeout(() => {
  process.stderr.write(`abi-driver: ${mode}: no result after 20 s\n`);
  process.exit(1);
}, 20000);

const poker = setInterval(() => {
  const want = x.test_poke_wanted();
  if (want === 1) {
    x.stack_wake();
    const g = x.__stack_pointer;
    g.value = typeof g.value === 'bigint' ? BigInt(x.stack_high()) : Number(x.stack_high());
  } else if (want === 2) {
    WebAssembly.promising(x.steal_poll)().catch((e) => problems.push(`steal_poll: ${e}`));
  }
}, 5);

let code;
try {
  await WebAssembly.promising(x._start)();
  code = 0;
} catch (e) {
  if (e instanceof ExitStatus) code = e.code;
  else { process.stderr.write(`host: ${e?.stack ?? e}\n`); code = 1; }
}
clearInterval(poker);

if (code === 0 && mode === 'nowait') {
  for (let i = 0; i < 5; i++) {
    await sleep(3);
    try {
      const r = x.poll_nowait();
      if (r !== 1) problems.push(`poll_nowait returned ${r}, not 1`);
    } catch (e) {
      problems.push(`poll_nowait: ${e.name}: ${e.message}`);
      break;
    }
  }
}
if (mode === 'waiters') {
  const w = kernel.waiters;
  const n = w.length ?? w.size;
  console.log(`waiters left at the host: ${n}`);
  if (n > 1) problems.push(`${n} waiters left after timer-only waits`);
}

clearTimeout(limit);
await sys.drainOutput?.();
for (const p of [...new Set(problems)]) process.stderr.write(`abi-driver: ${mode}: ${p}\n`);
process.exit(code !== 0 ? code : problems.length > 0 ? 1 : 0);
