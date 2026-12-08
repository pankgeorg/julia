// This file is a part of Julia. License is MIT: https://julialang.org/license

// The engine stack per kind of execution in this realm, two ways: the bound
// the loader uses (measureEngineStack), and a fit over the number of live
// values k, where depth(k) = S / (f + 8k), so 1/depth is linear in k with
// slope 8/S, which gives S in bytes and f, the rest of a frame, for whatever
// tier ran. Each recursion is run twice: the second may run a later tier.
import { recursionModule, exhaust, measureEngineStack } from '../../engine-stack.mjs';

function fit(points) {
  const n = points.length, mx = points.reduce((s, p) => s + p.k, 0) / n;
  const my = points.reduce((s, p) => s + 1 / p.depth, 0) / n;
  let sxy = 0, sxx = 0;
  for (const p of points) { sxy += (p.k - mx) * (1 / p.depth - my); sxx += (p.k - mx) ** 2; }
  const slope = sxy / sxx, icept = my - slope * mx;
  const S = 8 / slope, f = icept * S;
  const worst = Math.max(...points.map((p) => Math.abs(p.depth * (f + 8 * p.k) / S - 1)));
  return { bytes: Math.round(S), frameBytes: Math.round(f), worstMisfit: +worst.toFixed(4) };
}

export async function stackProbe() {
  const r = { realm: typeof window !== 'undefined' ? 'page' : 'worker' };
  r.loaderBound = await measureEngineStack();
  for (const kind of ['main', 'jspi']) {
    const runs = [[], []];
    for (const k of [0, 16, 64, 256, 1024]) {
      const module = await WebAssembly.compile(recursionModule(k));
      for (const run of [0, 1]) {
        const { depth, error, overflow } = await exhaust(module, kind);
        runs[run].push({ k, depth, error, overflow });
      }
    }
    r[kind] = {
      error: runs[0][0].error,
      allOverflowed: runs.every((pts) => pts.every((p) => p.overflow)),
      depths: runs.map((pts) => pts.map((p) => `${p.k}:${p.depth}`).join(' ')),
      fitFirst: fit(runs[0]), fitSecond: fit(runs[1]),
    };
  }
  return r;
}
