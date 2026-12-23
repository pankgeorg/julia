// This file is a part of Julia. License is MIT: https://julialang.org/license

import { readFileSync } from 'node:fs';
import { execFileSync } from 'node:child_process';

const [nm, symbols, flags, libraries, ...archives] = process.argv.slice(2);
const lines = path => readFileSync(path, 'utf8').trim().split(/\s+/);
const names = new Set(lines(symbols));
for (const wrap of lines(flags)) names.add('__wrap_' + wrap.slice('--wrap='.length));
const sdk = execFileSync(nm, ['-g', '--defined-only', '-P', ...archives], { encoding: 'utf8' });
for (const line of sdk.split('\n')) {
  const [name, kind] = line.split(/\s+/);
  // Julia supplies the stack guard. Pulling libc's private initializer duplicates it.
  if (name === '__init_ssp' || name === '__stack_chk_fail_local') continue;
  // libuv owns chdir and getcwd. The private libc cwd would pull in a second getcwd.
  if (name === '__wasilibc_cwd') continue;
  if (/^[TWDVBR]$/.test(kind)) names.add(name);
}
for (const name of [...names].sort()) console.log('--export=' + name);
console.log('--export-if-defined=__jl_command_functions');
for (const [i, name] of libraries.split(/\s+/).entries())
  console.log('--export-if-defined=__jl_dylib_v3_' + i + '_' + name);
