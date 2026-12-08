// This file is a part of Julia. License is MIT: https://julialang.org/license

// The engine stack that WebAssembly gets in an execution, measured, for a host
// that cannot read its engine's settings (src/wasm-host.h, "Stack").
//
// A function recurses until the engine's stack is exhausted, holding `live`
// distinct i64 values loaded from an exported memory across its call. A value
// live across a call is kept in the caller's frame by every tier, in a slot of
// at least 8 bytes, so `depth * 8 * live` is no more than the stack the engine
// gave the execution; the rest of each frame (a few hundred bytes at most
// against 8 KiB of values) is what makes it an underestimate.

const leb = (n) => {
  const o = [];
  do { let b = n & 0x7f; n >>>= 7; if (n) b |= 0x80; o.push(b); } while (n);
  return o;
};
const str = (s) => [...leb(s.length), ...new TextEncoder().encode(s)];
const sec = (id, body) => [id, ...leb(body.length), ...body];
const vec = (items) => [...leb(items.length), ...items.flat()];
const I32 = 0x7f, I64 = 0x7e;

// Exports `rec` (i32) -> i64, which never returns, `depth`, the deepest
// call reached (a mutable i32 global), and `memory`.
export function recursionModule(live) {
  const code = [0x23, 0, 0x41, 1, 0x6a, 0x24, 0];
  for (let i = 0; i < live; i++) code.push(0x41, ...sleb(i * 8 % 65536), 0x29, 3, 0, 0x21, ...leb(1 + i));
  code.push(0x20, 0, 0x41, 1, 0x6b, 0x10, 0);
  for (let i = 0; i < live; i++) code.push(0x20, ...leb(1 + i), 0x7c);
  const fn = [1, ...leb(live), I64, ...code, 0x0b];
  return new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...sec(1, vec([[0x60, 1, I32, 1, I64]])),
    ...sec(3, vec([[0]])),
    ...sec(5, vec([[0, 1]])),
    ...sec(6, vec([[I32, 1, 0x41, 0, 0x0b]])),
    ...sec(7, vec([[...str('rec'), 0, 0], [...str('depth'), 3, 0], [...str('memory'), 2, 0]])),
    ...sec(10, vec([[...leb(fn.length), ...fn]]))]);
}

function sleb(n) {
  const o = [];
  for (;;) {
    const b = n & 0x7f;
    n >>= 7;
    if ((n === 0 && !(b & 0x40)) || (n === -1 && (b & 0x40))) { o.push(b); return o; }
    o.push(b | 0x80);
  }
}

// Recurses to exhaustion once in an execution of `kind`: 'main', entered by a
// plain call from JavaScript, or 'jspi', entered through
// WebAssembly.promising. Returns { depth, error } (error: the engine's message).
export async function exhaust(module, kind) {
  const instance = await WebAssembly.instantiate(module);
  const { rec, depth } = instance.exports;
  let error = null;
  try {
    if (kind === 'jspi') await WebAssembly.promising(rec)(1);
    else rec(1);
  } catch (e) { error = `${e?.name}: ${e?.message}`; }
  return { depth: depth.value, error };
}

// A lower bound, in bytes, of the engine stack of each kind of execution:
// { main, jspi, smallest, ms }. Exhausting a stack of 1 MiB takes a few
// milliseconds.
export async function measureEngineStack({ live = 1024 } = {}) {
  const t = performance.now();
  const module = await WebAssembly.compile(recursionModule(live));
  const r = {};
  for (const kind of ['main', 'jspi']) {
    if (kind === 'jspi' && typeof WebAssembly.promising !== 'function') continue;
    const { depth, error } = await exhaust(module, kind);
    r[kind] = error === null ? null : depth * 8 * live;
  }
  r.smallest = Math.min(...Object.values(r).filter((v) => v !== null));
  r.ms = performance.now() - t;
  return r;
}
