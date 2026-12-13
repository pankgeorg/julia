// This file is a part of Julia. License is MIT: https://julialang.org/license

import { mkdtempSync, readdirSync, rmSync } from 'node:fs';
import { join } from 'node:path';
import { serialize, deserialize } from 'node:v8';
import { sandbox } from './sandbox.mjs';

export function stage(scratch, key) {
  return mkdtempSync(join(scratch, `.stage-${key}-${process.pid}-`));
}

export function recover(scratch) {
  for (const name of readdirSync(scratch)) {
    const match = /^\.stage-(?:prepare|[0-9a-f]{64})-([1-9][0-9]{0,6})-[A-Za-z0-9]{6}$/.exec(name);
    if (!match) continue;
    try {
      process.kill(Number(match[1]), 0);
    } catch (error) {
      if (error.code !== 'ESRCH') throw error;
      rmSync(join(scratch, name), { recursive: true, force: true });
    }
  }
}

export async function worker({ scratch, key = 'prepare', wasm, timeout = 120000, bytes = 4 << 20 }, job) {
  const cwd = stage(scratch, key);
  try {
    const input = serialize({ ...job, bytes });
    return await new Promise((resolve, reject) => {
      const child = sandbox(cwd, wasm, ['--stack-size=20480', '--wasm-stack-switching-stack-size=20480',
        '--max-old-space-size=512', '--wasm-max-mem-pages=65536', '/host/pkgimage-builder/worker.mjs', '/boot.wasm']);
      let failure, size = 0, log = '';
      const chunks = [];
      const stop = reason => {
        if (failure) return;
        failure = reason;
        child.kill('SIGKILL');
      };
      const timer = setTimeout(() => stop('worker timeout'), timeout);
      child.on('error', error => { failure = error.message; });
      child.stdin.on('error', error => { if (error.code !== 'EPIPE') stop(error.message); });
      child.stdin.end(input);
      child.stdout.on('data', chunk => {
        if ((size += chunk.length) > bytes) stop('worker output limit');
        else chunks.push(chunk);
      });
      child.stderr.on('data', chunk => {
        if (log.length < 8192) log += chunk.toString();
      });
      child.on('close', (status, signal) => {
        clearTimeout(timer);
        if (failure || status !== 0) return reject(Error(failure || 'worker exit ' + (signal ?? status) + ' ' + log));
        try { resolve(deserialize(Buffer.concat(chunks))); } catch (e) { reject(e); }
      });
    });
  } finally {
    rmSync(cwd, { force: true, recursive: true });
  }
}
