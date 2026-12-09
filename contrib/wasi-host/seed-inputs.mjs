// This file is a part of Julia. License is MIT: https://julialang.org/license

import { createHash } from 'node:crypto';
import * as fs from 'node:fs';
import { posix } from 'node:path';
import { resolveIn } from './wasi.mjs';

async function fileDigest(path) {
  const hash = createHash('sha256');
  for await (const chunk of fs.createReadStream(path)) hash.update(chunk);
  return hash.digest('hex');
}

export async function imageInputKey(moduleBytes, args, env, sourceList, preopens) {
  const separator = args.indexOf('--', 1);
  const program = separator < 0 ? undefined : args[separator + 1];
  if (!program) throw new Error('--reproducible-image requires Julia options followed by -- PROGRAM [args...]');
  const options = [args[0]];
  let heap;
  for (let i = 1; i < separator; i++) {
    const arg = args[i];
    const option = arg.split('=', 1)[0];
    if (option === '--output-ji' || option === '--output-unopt-bc') {
      options.push(option);
      if (arg === option) i++;
      continue;
    }
    if (arg === '-J' || arg === '--sysimage') heap = args[i + 1];
    else if (arg.startsWith('-J')) heap = arg.slice(2);
    else if (option === '--sysimage') heap = arg.slice(option.length + 1);
    options.push(arg);
    if (arg === '-J' || arg === '--sysimage') options.push(args[++i]);
  }
  const cwd = env.PWD ?? '/';
  const mounts = preopens.map(({ host, guest }) => ({ host, guest: posix.resolve(guest) }))
    .sort((a, b) => b.guest.length - a.guest.length);
  function hostFile(path) {
    const mount = mounts.find(({ guest }) => guest === '/' || path === guest || path.startsWith(guest + '/'));
    if (!mount) throw new Error(`image input is outside the guest preopens: ${path}`);
    const file = resolveIn(fs, mount.host, mount.host, posix.relative(mount.guest, path), true);
    if (typeof file !== 'string') throw new Error(`cannot resolve guest image input: ${path}`);
    return file;
  }
  const paths = sourceList ? fs.readFileSync(sourceList, 'utf8').split('\n').filter(Boolean) : [];
  const files = [];
  const guestPaths = new Set([program, ...paths].map(path => posix.resolve(cwd, path)));
  for (const path of [...guestPaths].sort()) files.push([path, await fileDigest(hostFile(path))]);
  const inputs = [options, args.slice(separator + 1), Object.entries(env).sort(), files,
    heap === undefined ? null : await fileDigest(hostFile(posix.resolve(cwd, heap)))];
  const moduleDigest = createHash('sha256').update(moduleBytes).digest();
  return createHash('sha256').update('Julia WASI image inputs\0').update(moduleDigest)
    .update(JSON.stringify(inputs)).digest();
}

export function seedInputs(seed, epochSeconds = '0') {
  if (!/^\d+$/.test(epochSeconds)) throw new Error('SOURCE_DATE_EPOCH must be a nonnegative integer');
  const epoch = BigInt(epochSeconds) * 1000000000n;
  const counter = Buffer.alloc(8);
  let block = Buffer.alloc(0);
  let offset = 0;
  let elapsed = 0n;
  let cpu = 0n;

  // A logical microsecond elapses per observation, independently of host load.
  const tick = () => {
    cpu += 1000n;
    return (elapsed += 1000n);
  };
  return {
    realtimeNs: () => epoch + tick(),
    monotonicNs: tick,
    cpuNs: () => { tick(); return cpu; },
    advanceClock(deadline) {
      if (elapsed < deadline) elapsed = deadline;
    },
    randomFill(out) {
      let written = 0;
      while (written < out.length) {
        if (offset === block.length) {
          block = createHash('sha256').update(seed).update(counter).digest();
          counter.writeBigUInt64LE(counter.readBigUInt64LE() + 1n);
          offset = 0;
        }
        const n = Math.min(out.length - written, block.length - offset);
        out.set(block.subarray(offset, offset + n), written);
        written += n;
        offset += n;
      }
    },
  };
}
