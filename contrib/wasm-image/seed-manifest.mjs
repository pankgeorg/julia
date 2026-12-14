// This file is a part of Julia. License is MIT: https://julialang.org/license

import { spawnSync } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync, symlinkSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { dirname, join, resolve } from 'node:path';

const [tool, arch, layout, manifest] = process.argv.slice(2);
const { header, members } = JSON.parse(readFileSync(manifest, 'utf8'));
const directory = mkdtempSync(join(tmpdir(), 'julia-wasm-seed-'));
const trial = join(directory, 'manifest.json');

function reject(label, entries, diagnostic) {
  writeFileSync(trial, JSON.stringify({ header, members: entries }));
  const result = spawnSync(tool, ['verify', trial, arch, layout], { encoding: 'utf8' });
  if (result.error) throw result.error;
  if (result.status !== 1 || !result.stderr.includes(diagnostic)) {
    throw new Error(`${label}: unexpected verifier result (${result.status})\n${result.stdout}${result.stderr}`);
  }
  console.log(`seed manifest (${label}): ${result.stderr.trim()}`);
}

try {
  for (const { name } of members) {
    symlinkSync(resolve(dirname(manifest), name), join(directory, name));
  }
  const [first, second, ...rest] = members;
  reject('permuted', [second, first, ...rest], 'manifest members missing or out of order');
  reject('duplicate', [first, first, ...rest], 'manifest members missing or out of order');
  rmSync(join(directory, second.name));
  reject('missing file', members, 'No such file or directory');
} finally {
  rmSync(directory, { recursive: true, force: true });
}
