// This file is a part of Julia. License is MIT: https://julialang.org/license

// Engine facts a WebAssembly host depends on, measured in the realm that
// runs this module (a page or a worker). Returns a plain object.

const leb = (n) => {
  n = BigInt(n);
  const o = [];
  do { let b = Number(n & 0x7fn); n >>= 7n; if (n) b |= 0x80; o.push(b); } while (n);
  return o;
};
const str = (s) => [...leb(s.length), ...new TextEncoder().encode(s)];
const sec = (id, body) => [id, ...leb(body.length), ...body];
const vec = (items) => [...leb(items.length), ...items.flat()];
const mod = (...sections) => new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0, ...sections.flat()]);
const I32 = 0x7f, I64 = 0x7e;
const functype = (params, results) => [0x60, ...vec(params.map((p) => [p])), ...vec(results.map((r) => [r]))];
const body = (code) => { const b = [0, ...code, 0x0b]; return [...leb(b.length), ...b]; };

// () -> () whose body is `code`.
const voidFunc = (code) => mod(
  sec(1, vec([functype([], [])])), sec(3, vec([[0]])), sec(10, vec([body(code)])));

// A module importing m.f: () -> i32 and exporting g calling it.
const jspiModule = mod(
  sec(1, vec([functype([], [I32])])),
  sec(2, vec([[...str('m'), ...str('f'), 0, 0]])),
  sec(3, vec([[0]])),
  sec(7, vec([[...str('g'), 0, 1]])),
  sec(10, vec([body([0x10, 0])])));

// A memory (64-bit when `is64`) of 1 page, with maximum `max` pages if
// given, and grow(pages) exported.
const growModule = (is64, max = null) => {
  const P = is64 ? I64 : I32;
  const flags = (is64 ? 4 : 0) | (max === null ? 0 : 1);
  const limits = [flags, ...leb(1), ...(max === null ? [] : leb(max))];
  return mod(
    sec(1, vec([functype([P], [P])])),
    sec(3, vec([[0]])),
    sec(5, vec([limits])),
    sec(7, vec([[...str('grow'), 0, 0], [...str('mem'), 2, 0]])),
    sec(10, vec([body([0x20, 0, 0x40, 0])])));
};

// Whether an instance can grow from 1 page to `pages`.
async function canGrowTo(is64, pages) {
  try {
    const { instance } = await WebAssembly.instantiate(growModule(is64));
    const r = instance.exports.grow(is64 ? BigInt(pages - 1) : pages - 1);
    return Number(r) !== -1;
  } catch { return false; }
}

// The most pages a memory with no declared maximum grows to.
async function maxPages(is64) {
  let lo = 1, hi = 2;
  while (await canGrowTo(is64, hi)) { lo = hi; hi *= 2; if (hi > 2 ** 40) return `> ${lo}`; }
  while (hi - lo > 1) {
    const mid = Math.floor((lo + hi) / 2);
    if (await canGrowTo(is64, mid)) lo = mid; else hi = mid;
  }
  return lo;
}

async function tryCompile(bytes) {
  try { await WebAssembly.compile(bytes); return 'ok'; } catch (e) { return `${e.name}: ${e.message}`; }
}

// A module with a custom section making it `n` bytes long.
function sizedModule(n) {
  const name = str('pad');
  const len = n - 8 - 1 - 5;
  const lenBytes = [0x80 | (len & 0x7f), 0x80 | ((len >> 7) & 0x7f), 0x80 | ((len >> 14) & 0x7f),
    0x80 | ((len >> 21) & 0x7f), (len >> 28) & 0x0f];
  const b = new Uint8Array(n);
  b.set([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0, 0, ...lenBytes, ...name]);
  return b;
}

export async function probe() {
  const r = {};
  r.userAgent = typeof navigator !== 'undefined' ? navigator.userAgent : null;
  r.realm = typeof window !== 'undefined' ? 'page' : 'worker';
  r.crossOriginIsolated = typeof crossOriginIsolated !== 'undefined' ? crossOriginIsolated : null;
  r.SharedArrayBuffer = typeof SharedArrayBuffer === 'function';
  r.jspiApi = typeof WebAssembly.Suspending === 'function' && typeof WebAssembly.promising === 'function';
  if (r.jspiApi) {
    try {
      const f = new WebAssembly.Suspending(() => new Promise((res) => setTimeout(() => res(41), 1)));
      const { instance } = await WebAssembly.instantiate(jspiModule, { m: { f } });
      const g = WebAssembly.promising(instance.exports.g);
      r.jspiSuspends = (await g()) + 1 === 42;
      try { instance.exports.g(); r.jspiPlainCall = 'returned'; } catch (e) { r.jspiPlainCall = `${e.constructor.name}: ${e.message}`; }
    } catch (e) { r.jspiSuspends = `${e.name}: ${e.message}`; }
  }
  r.memory64 = await tryCompile(growModule(true));
  r.memory64JsApi = (() => {
    try { const m = new WebAssembly.Memory({ initial: 1n, address: 'i64' }); return `ok (${m.buffer.byteLength} bytes)`; } catch (e) {
      try { const m = new WebAssembly.Memory({ initial: 1, index: 'i64' }); return `ok with index: (${m.buffer.byteLength})`; } catch (e2) { return `${e.name}: ${e.message}`; }
    }
  })();
  r.memory64DeclaredMax16GiB = await tryCompile(growModule(true, 2 ** 18));
  r.memory64DeclaredMaxOver16GiB = await tryCompile(growModule(true, 2 ** 18 + 1));
  r.memory64DeclaredMax2p32Pages = await tryCompile(growModule(true, 2 ** 32));
  r.memory64DeclaredMax2p48Pages = await tryCompile(growModule(true, 2 ** 48));
  r.memory64MaxPagesReached = await maxPages(true);
  r.memory32MaxPagesReached = await maxPages(false);
  r.exnref = WebAssembly.validate(voidFunc([0x1f, 0x40, 0x00, 0x0b]));
  r.legacyEH = WebAssembly.validate(voidFunc([0x06, 0x40, 0x0b]));
  r.tailCall = WebAssembly.validate(voidFunc([0x12, 0x00]));
  for (const mb of [4, 7.9, 8.1, 16]) {
    const b = sizedModule(Math.round(mb * 2 ** 20));
    try { new WebAssembly.Module(b); r[`syncCompile${mb}MiB`] = 'ok'; } catch (e) { r[`syncCompile${mb}MiB`] = `${e.name}: ${e.message}`; }
  }
  try {
    const i = new Int32Array(new SharedArrayBuffer(4));
    const t = performance.now();
    Atomics.wait(i, 0, 0, 10);
    r.atomicsWait = `ok (${(performance.now() - t).toFixed(1)} ms)`;
  } catch (e) { r.atomicsWait = `${e.name}: ${e.message}`; }
  try {
    const root = await navigator.storage.getDirectory();
    const fh = await root.getFileHandle('probe', { create: true });
    r.opfs = 'ok';
    if (typeof fh.createSyncAccessHandle === 'function') {
      try {
        const h = await fh.createSyncAccessHandle();
        const n = h.write(new Uint8Array([1, 2, 3]), { at: 0 });
        const back = new Uint8Array(3);
        h.read(back, { at: 0 });
        h.close();
        r.opfsSyncAccess = n === 3 && back[2] === 3 ? 'ok' : 'wrong data';
      } catch (e) { r.opfsSyncAccess = `${e.name}: ${e.message}`; }
    } else r.opfsSyncAccess = 'no createSyncAccessHandle';
    await root.removeEntry('probe');
  } catch (e) { r.opfs = `${e.name}: ${e.message}`; }
  r.deviceMemoryGiB = typeof navigator !== 'undefined' ? navigator.deviceMemory ?? null : null;
  r.hardwareConcurrency = typeof navigator !== 'undefined' ? navigator.hardwareConcurrency : null;
  return r;
}
