// This file is a part of Julia. License is MIT: https://julialang.org/license

// The engine stack that WebAssembly gets in an execution, measured, for a host
// that cannot read its engine's settings (src/wasm-host.h, "Stack").
//
// `rec(n)` recurses until the engine's stack is exhausted. Each level holds
// `live` i64 values across its call: each is loaded from the level's region
// of an exported memory and offset by `n`, so they differ from level to
// level, and all are added to the result after the call returns. Deeper
// levels store into the same region, so no tier may reload a value after
// the call instead of keeping it; a value kept across a call is on the stack,
// in a slot of at least 8 bytes in the caller's frame or saved by a callee.
// The call goes through a table the embedder fills, and `rec(0)` returns.
// So `(depth - 1) * 8 * live`, for the levels that completed their loads, is
// no more than the stack the engine gave the execution; it leaves out the
// frames below the first level and what remains above the last.

import { isStackExhaustion } from './julia.mjs';

const leb = (n) => {
  const o = [];
  do { let b = n & 0x7f; n >>>= 7; if (n) b |= 0x80; o.push(b); } while (n);
  return o;
};
const sleb = (n) => {
  const o = [];
  for (;;) {
    const b = n & 0x7f;
    n >>= 7;
    if ((n === 0 && !(b & 0x40)) || (n === -1 && (b & 0x40))) { o.push(b); return o; }
    o.push(b | 0x80);
  }
};
const str = (s) => [...leb(s.length), ...new TextEncoder().encode(s)];
const sec = (id, body) => [id, ...leb(body.length), ...body];
const vec = (items) => [...leb(items.length), ...items.flat()];
const I32 = 0x7f, I64 = 0x7e, FUNCREF = 0x70;

// Exports `rec` (i32) -> i64, `depth` (a mutable i32 global: the levels
// entered and not yet returned from), `table` (whose element 0 `rec` calls)
// and `memory`.
export function recursionModule(live) {
  const region = live * 8;
  if (2 * region > 65536 || live < 0) throw new RangeError('live must be at most 4096');
  const depthPlus = (d) => [0x23, 0, 0x41, ...sleb(d), 0x6a, 0x24, 0];
  const code = [
    ...depthPlus(1),
    0x20, 0, 0x45, 0x04, 0x40, ...depthPlus(-1), 0x42, 0, 0x0f, 0x0b,
    0x20, 0, 0x41, 1, 0x71, 0x41, ...sleb(region), 0x6c, 0x21, 1,
  ];
  for (let i = 0; i < live; i++)
    code.push(0x20, 1, 0x29, 3, ...leb(8 * i), 0x20, 0, 0xad, 0x7c, 0x21, ...leb(2 + i));
  code.push(0x20, 0, 0x41, 1, 0x6b, 0x41, 0, 0x11, 0, 0, 0x21, ...leb(2 + live));
  code.push(0x20, 1, 0x20, ...leb(2 + live), 0x37, 3, 0);
  code.push(0x20, ...leb(2 + live));
  for (let i = 0; i < live; i++) code.push(0x20, ...leb(2 + i), 0x7c);
  code.push(...depthPlus(-1));
  const locals = [[1, I32], [live + 1, I64]].filter(([n]) => n > 0).map(([n, t]) => [...leb(n), t]);
  const fn = [...vec(locals), ...code, 0x0b];
  return new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...sec(1, vec([[0x60, 1, I32, 1, I64]])),
    ...sec(3, vec([[0]])),
    ...sec(4, vec([[FUNCREF, 0, 1]])),
    ...sec(5, vec([[0, 1]])),
    ...sec(6, vec([[I32, 1, 0x41, 0, 0x0b]])),
    ...sec(7, vec([[...str('rec'), 0, 0], [...str('depth'), 3, 0], [...str('table'), 1, 0],
      [...str('memory'), 2, 0]])),
    ...sec(10, vec([[...leb(fn.length), ...fn]]))]);
}

// Recurses to exhaustion once in an execution of `kind`: 'main', entered by a
// plain call from JavaScript, or 'jspi', entered through
// WebAssembly.promising. Returns { depth, error, overflow }: `overflow` is
// whether the recursion ended in the engine's stack overflow and nothing else.
export async function exhaust(module, kind) {
  const instance = await WebAssembly.instantiate(module);
  const { rec, depth, table } = instance.exports;
  table.set(0, rec);
  const returned = rec(3);
  if (typeof returned !== 'bigint' || depth.value !== 0) throw new Error('the recursion probe does not return');
  let error = null;
  try {
    if (kind === 'jspi') await WebAssembly.promising(rec)(0x7fffffff);
    else rec(0x7fffffff);
  } catch (e) { error = e; }
  return {
    depth: depth.value,
    error: error === null ? null : `${error?.name}: ${error?.message}`,
    overflow: error !== null && isStackExhaustion(error),
  };
}

// A lower bound, in bytes, of the engine stack of each kind of execution in
// `kinds` ('main', 'jspi'): { [kind]: bytes, errors: {[kind]: message}, ms }.
// A kind whose recursion did not end in the engine's stack overflow, or
// that the engine does not have, is absent (with its reason in `errors`).
export async function measureEngineStack({ live = 1024, kinds = ['main', 'jspi'] } = {}) {
  const t = performance.now();
  const module = await WebAssembly.compile(recursionModule(live));
  const r = { errors: {} };
  for (const kind of kinds) {
    if (kind === 'jspi' && typeof WebAssembly.promising !== 'function') { r.errors[kind] = 'no JSPI'; continue; }
    const { depth, error, overflow } = await exhaust(module, kind);
    if (overflow && depth > 1) r[kind] = (depth - 1) * 8 * live;
    else r.errors[kind] = error === null ? 'the recursion returned' : `not a stack overflow: ${error}`;
  }
  r.ms = performance.now() - t;
  return r;
}
