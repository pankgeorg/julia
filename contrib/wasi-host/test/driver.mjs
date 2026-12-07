// This file is a part of Julia. License is MIT: https://julialang.org/license

// Runs a test module like run.mjs, and while the module waits, calls its
// export test_poke() whenever test_poke_wanted() says so (from a host timer,
// that is from outside the waiting execution).

import { readFileSync } from 'node:fs';
import process from 'node:process';
import { instantiate } from '../run.mjs';
import { ExitStatus } from '../kernel.mjs';

const [file, ...args] = process.argv.slice(2);
const env = { ...process.env, PWD: process.cwd() };
const { instance, sys } = instantiate(readFileSync(file), { args: [file, ...args], env });
const x = instance.exports;
const timer = setInterval(() => {
  if (x.test_poke_wanted && x.test_poke_wanted()) x.test_poke();
}, 50);
let code;
try {
  await WebAssembly.promising(x._start)();
  code = 0;
} catch (e) {
  if (e instanceof ExitStatus) code = e.code;
  else { process.stderr.write(`host: ${e?.stack ?? e}\n`); code = 1; }
}
clearInterval(timer);
await sys.drainOutput();
sys.resetTerminal();
process.exit(code);
