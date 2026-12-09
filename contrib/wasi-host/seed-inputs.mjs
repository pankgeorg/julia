// This file is a part of Julia. License is MIT: https://julialang.org/license

import { createHash } from 'node:crypto';

export function seedInputs(moduleBytes) {
  const seed = createHash('sha256').update(moduleBytes).digest();
  const counter = Buffer.alloc(8);
  let block = Buffer.alloc(0);
  let offset = 0;
  let elapsed = 0n;

  // A logical microsecond elapses per observation, independently of host load.
  const tick = () => (elapsed += 1000n);
  return {
    realtimeNs: () => 0n,
    monotonicNs: tick,
    cpuNs: tick,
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
