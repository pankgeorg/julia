// This file is a part of Julia. License is MIT: https://julialang.org/license

import { execFileSync, spawn } from 'node:child_process';
import { join } from 'node:path';

export const offline = { JULIA_PKG_OFFLINE: 'true', JULIA_PKG_SERVER: 'http://127.0.0.1:9' };
for (const key of ['http_proxy', 'https_proxy', 'all_proxy', 'no_proxy'])
  offline[key] = offline[key.toUpperCase()] = key === 'no_proxy' ? '127.0.0.1,localhost' : offline.JULIA_PKG_SERVER;

export const workerFiles = [
  'pkgimage-builder/worker.mjs', 'pkgimage-builder/sources.mjs', 'pkgimage-builder/sandbox.mjs',
  'pkgimage-builder/cache.jl', 'pkgimage-builder/replay.jl', 'test/guest-pkgimage-emit/modules.jl',
  'test/guest-pkgimage-browser/witness.mjs',
  'code-install.mjs', 'http.mjs', 'image-data.mjs', 'image-data-node.mjs', 'instance.mjs', 'julia.mjs',
  'kernel.mjs', 'loopback.mjs', 'memfs.mjs', 'node.mjs', 'pkgimage-chunk.mjs', 'pkgimage-emit.mjs',
  'pkgimage-format.mjs', 'pkgimage-load.mjs', 'pkgimage-wire.mjs', 'run.mjs', 'seed-inputs.mjs',
  'uv.mjs', 'wasi.mjs', 'web.mjs',
];

function nodeLibraries() {
  const output = execFileSync('/usr/bin/ldd', [process.execPath], { env: offline, encoding: 'utf8' });
  return [...output.matchAll(/^\s*(?:\S+ => )?(\/\S+) \(0x[0-9a-f]+\)$/gm)].map(m => m[1]);
}

export function sandbox(stage, wasm, args) {
  const mounts = ['--ro-bind', process.execPath, '/node', '--ro-bind', wasm, '/boot.wasm'];
  for (const lib of nodeLibraries()) mounts.push('--ro-bind', lib, lib);
  for (const file of workerFiles)
    mounts.push('--ro-bind', join(import.meta.dirname, '..', file), '/host/' + file);
  return spawn('/usr/bin/bwrap', [
    '--unshare-user', '--disable-userns', '--unshare-net', '--unshare-pid', '--unshare-ipc',
    '--unshare-uts', '--new-session', '--die-with-parent', ...mounts,
    '--size', String(4 << 20), '--tmpfs', '/tmp', '--bind', stage, '/stage',
    '--chdir', '/stage', '--remount-ro', '/', '--', '/node',
    '--permission', '--disable-sigusr1', '--allow-fs-read=/host', '--allow-fs-read=/boot.wasm', ...args,
  ], { cwd: stage, env: { ...offline, HOME: '/stage', TMPDIR: '/tmp' }, stdio: 'pipe' });
}
