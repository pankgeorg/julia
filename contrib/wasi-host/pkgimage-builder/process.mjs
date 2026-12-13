// This file is a part of Julia. License is MIT: https://julialang.org/license

import { spawn } from 'node:child_process';
import { mkdtempSync, rmSync } from 'node:fs';
import { join } from 'node:path';
import { serialize, deserialize } from 'node:v8';

export const offline = { JULIA_PKG_OFFLINE: 'true', JULIA_PKG_SERVER: 'http://127.0.0.1:9' };
for (const key of ['http_proxy', 'https_proxy', 'all_proxy', 'no_proxy'])
  offline[key] = offline[key.toUpperCase()] = key === 'no_proxy' ? '127.0.0.1,localhost' : offline.JULIA_PKG_SERVER;

export async function worker({ scratch, wasm, timeout = 120000, bytes = 4 << 20 }, job) {
  const cwd = mkdtempSync(join(scratch, 'work-'));
  try {
    const input = serialize({ ...job, bytes });
    return await new Promise((resolve, reject) => {
      const child = spawn(process.execPath, ['--permission', '--disable-sigusr1',
        '--allow-fs-read=' + join(import.meta.dirname, '..'),
        '--allow-fs-read=' + wasm, '--stack-size=20480', '--wasm-stack-switching-stack-size=20480',
        '--max-old-space-size=512', '--wasm-max-mem-pages=65536', join(import.meta.dirname, 'worker.mjs'), wasm],
      { cwd, env: { ...offline, HOME: cwd, TMPDIR: cwd }, stdio: 'pipe' });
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
