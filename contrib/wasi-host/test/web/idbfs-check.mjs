// This file is a part of Julia. License is MIT: https://julialang.org/license

// Checks and measurements of the persistent mount (idbfs.mjs) without a
// module, run by idbfs-check.html in a dedicated worker (or in the page with
// where=page). Each step is one page load; steps that verify what an earlier
// one stored run on the same browser profile (serve.mjs --keep-profile).
//   step=write      writes files of every shape below /p, records what it
//                   wrote, and closes the mount
//   step=verify     a new page: reads /p back and compares every byte and
//                   stat field with the record; then checks the store's
//                   other behaviours (lock, ENOSPC, clear, export)
//   step=client     worker save and clear failures, and boot finalization (page)
//   step=fill&files=N&bytes=B   a depot-like tree of N files, B bytes in all
//   step=hydrate    a new page: the time to mount the store
//   step=suspend    the cost of one IndexedDB round trip per operation, with
//                   and without a JSPI suspension around it
//   step=opfs       the same small-file workload on OPFS synchronous access
//                   handles
// Results are lines "RESULT {json}" in the log; status 0 if every check
// passed.

import { MemFS, addTar } from '../../memfs.mjs';
import { mountPersistent, deleteStore } from '../../idbfs.mjs';

const inWorker = typeof document === 'undefined';
const q = new URLSearchParams(inWorker ? self.name : location.search);
const step = q.get('step');
const STORE = q.get('store') ?? 'check-store';
const post = (p, b) => fetch(p, { method: 'POST', body: b });
const log = (s) => post('/log', s);
const enc = new TextEncoder();
let failures = 0;
const check = (ok, what) => { if (!ok) { failures++; log(`FAIL ${what}`); } return ok; };
const result = (r) => log(`RESULT ${JSON.stringify(r)}`);

// Deterministic contents.
function bytes(n, seed) {
  const u8 = new Uint8Array(n);
  let x = seed * 2654435761 >>> 0 || 1;
  for (let i = 0; i < n; i++) { x ^= x << 13; x ^= x >>> 17; x ^= x << 5; u8[i] = x & 0xff; }
  return u8;
}
async function digest(u8) {
  const d = new Uint8Array(await crypto.subtle.digest('SHA-256', u8));
  return Array.from(d, (b) => b.toString(16).padStart(2, '0')).join('');
}

// Every node below `dir` as path -> fields, contents as a digest.
async function snapshot(fs, dir) {
  const out = {};
  const walk = async (p) => {
    for (const name of fs.readdirSync(p).sort()) {
      const path = `${p}/${name}`;
      const st = fs.lstatSync(path, { bigint: true });
      const r = { ino: `${st.ino}`, dev: `${st.dev}`, mode: `${st.mode}`, nlink: `${st.nlink}`, uid: `${st.uid}`,
        gid: `${st.gid}`, size: `${st.size}`, mtimeNs: `${st.mtimeNs}`, atimeNs: `${st.atimeNs}`,
        ctimeNs: `${st.ctimeNs}`, birthtimeNs: `${st.birthtimeNs}` };
      if (st.isSymbolicLink()) r.target = fs.readlinkSync(path);
      else if (st.isFile()) {
        const fd = fs.openSync(path, 0);
        const b = new Uint8Array(Number(st.size));
        fs.readSync(fd, b, 0, b.length, 0);
        fs.closeSync(fd);
        r.sha = await digest(b);
      }
      out[path] = r;
      if (st.isDirectory()) await walk(path);
    }
  };
  await walk(dir);
  return out;
}

async function stepWrite() {
  await deleteStore(STORE).catch(() => {});
  const fs = new MemFS();
  const m = await mountPersistent(fs, '/p', { name: STORE });
  check(m.persistent, `persistent: ${m.reason}`);
  const write = (path, u8, flags = 'w', pos = null) => {
    const fd = fs.openSync(path, flags, 0o644);
    fs.writeSync(fd, u8, 0, u8.length, pos);
    fs.closeSync(fd);
  };
  fs.mkdirSync('/p/home/notebooks', { recursive: true });
  fs.mkdirSync('/p/depot/artifacts/abc/bin', { recursive: true });
  write('/p/home/notebooks/nb.jl', enc.encode('# A saved notebook\n'));
  // Replaced by rename over an existing file, and a directory renamed into place.
  write('/p/depot/old.toml', enc.encode('old'));
  write('/p/depot/new.toml.tmp', enc.encode('new contents'));
  fs.renameSync('/p/depot/new.toml.tmp', '/p/depot/old.toml');
  fs.mkdirSync('/p/depot/packages/X/tmp-123', { recursive: true });
  write('/p/depot/packages/X/tmp-123/Project.toml', enc.encode('name = "X"\n'));
  fs.renameSync('/p/depot/packages/X/tmp-123', '/p/depot/packages/X/aBcDe');
  // Symbolic links, relative and absolute, and a hard link.
  write('/p/depot/artifacts/abc/bin/tool', bytes(3000, 1));
  fs.chmodSync('/p/depot/artifacts/abc/bin/tool', 0o755);
  fs.symlinkSync('bin/tool', '/p/depot/artifacts/abc/tool-link');
  fs.symlinkSync('/p/depot/artifacts/abc', '/p/depot/artifacts/def');
  fs.linkSync('/p/depot/old.toml', '/p/depot/hard.toml');
  // Times with sub-second precision.
  write('/p/depot/stamp', enc.encode('t'));
  fs.utimesSync('/p/depot/stamp', 1700000000.123456789, 1700000001.987654321);
  // Truncation down and up, a sparse write, appends.
  write('/p/home/trunc', bytes(5000, 2));
  let fd = fs.openSync('/p/home/trunc', 'r+');
  fs.ftruncateSync(fd, 100);
  fs.ftruncateSync(fd, 3000);
  fs.closeSync(fd);
  write('/p/home/sparse', bytes(10, 3), 'w', 5 * (1 << 20) + 7);
  for (let i = 0; i < 5; i++) write('/p/home/log', enc.encode(`line ${i}\n`), 'a');
  // A large file in 64 KiB writes, flushed along the way: only touched
  // chunks are written.
  const big = bytes(40 << 20, 4);
  fd = fs.openSync('/p/home/big', 'w');
  for (let o = 0; o < big.length; o += 65536) fs.writeSync(fd, big, o, 65536, o);
  fs.closeSync(fd);
  await m.flush();
  const before = m.stats().written;
  fd = fs.openSync('/p/home/big', 'r+');
  fs.writeSync(fd, bytes(65536, 5), 0, 65536, 20 << 20);
  big.set(bytes(65536, 5), 20 << 20);
  fs.closeSync(fd);
  await m.flush();
  const rewrite = m.stats().written - before;
  check(rewrite <= 2 << 20, `a 64 KiB write into a 40 MiB file stored ${rewrite} bytes`);
  // Unlinked while open: readable through the descriptor, gone after.
  write('/p/home/gone', enc.encode('soon gone'));
  const open = fs.openSync('/p/home/gone', 'r');
  fs.unlinkSync('/p/home/gone');
  const b = new Uint8Array(9);
  fs.readSync(open, b, 0, 9, 0);
  check(new TextDecoder().decode(b) === 'soon gone', 'read of an unlinked open file');
  // A directory created and removed, a readdir while entries change.
  fs.mkdirSync('/p/home/d/e', { recursive: true });
  for (const name of fs.readdirSync('/p/home')) if (name === 'd') { fs.rmdirSync('/p/home/d/e'); fs.rmdirSync('/p/home/d'); }
  // Across devices.
  fs.mkdirSync('/tmp');
  write('/tmp/x', enc.encode('x'));
  let code = null;
  try { fs.renameSync('/tmp/x', '/p/home/x'); } catch (e) { code = e.code; }
  check(code === 'EXDEV', `rename across devices: ${code}`);
  code = null;
  try { fs.renameSync('/p', '/q'); } catch (e) { code = e.code; }
  check(code === 'EBUSY', `rename of the mount root: ${code}`);
  const snap = await snapshot(fs, '/p');
  fs.closeSync(open);
  await m.close();
  await post('/out', JSON.stringify(snap));
  result({ step, files: Object.keys(snap).length, stats: m.stats() });
}

async function checkPublication() {
  const name = STORE + '-publication';
  const open = () => mountPersistent(new MemFS(), '/p', { name, idleMs: 60000, temporary: '/tmp' });
  const m = await open();
  const fs = m.fs;
  const text = (reader, path) => new TextDecoder().decode(reader.fs.node(path, false, 'read').bytes());
  for (const path of ['/empty', '/p/empty']) {
    fs.closeSync(fs.openSync(path, 'w'));
    fs.utimesSync(path, 1n, 2n);
    fs.closeSync(fs.openSync(path, 'w'));
    const st = fs.statSync(path, { bigint: true });
    check(st.mtimeNs > 2n && st.ctimeNs === st.mtimeNs, 'truncate empty ' + path);
  }

  fs.addFile('/p/file', enc.encode('complete'));
  await m.flush();
  fs.mkdirSync('/p/first');
  m.checkpoint(true);
  fs.mkdirSync('/p/second');
  m.checkpoint(true);
  const fd = fs.openSync('/p/file', 'w');
  fs.writeSync(fd, enc.encode('part'));
  await m.pending;
  const before = await open();
  check(text(before, '/p/file') === 'complete', 'queued automatic checkpoint published a partial replacement');
  await before.close();
  fs.writeSync(fd, enc.encode(' two'));
  fs.closeSync(fd);
  fs.addFile('/p/source', enc.encode('original'));
  await m.flush();

  let pending;
  const watch = fs.watchFile('/p/source', (event) => { if (event === 1) pending = m.flush(); });
  fs.renameSync('/p/source', '/p/file');
  check(!!pending, 'watch received rename');
  await pending;
  watch.close();
  const verify = async (label) => {
    const reader = await open();
    const names = reader.fs.readdirSync('/p');
    check(!names.includes('source') && names.includes('file') && text(reader, '/p/file') === 'original',
      label + ' lost rename or bytes');
    await reader.close();
  };
  await verify('checkpoint inside watch');
  await m.close();
  await verify('after close');

  const writer = await open();
  const tree = writer.fs;
  check(tree.statSync('/p').dev === tree.statSync('/tmp').dev, 'same device for staging');
  tree.mkdirSync('/tmp/stage');
  tree.addFile('/tmp/stage/data', enc.encode('contents'));
  tree.addFile('/tmp/other', enc.encode('temporary'));
  tree.linkSync('/tmp/stage/data', '/tmp/alias');
  await writer.flush();
  check(!writer.stored.has(tree.statSync('/tmp/other').ino), 'temporary inode persisted');
  tree.renameSync('/tmp/stage', '/p/installed');
  await writer.close();
  const installed = await open();
  check(installed.fs.readdirSync('/tmp').length === 0 && text(installed, '/p/installed/data') === 'contents' &&
    installed.fs.statSync('/p/installed/data').nlink === 1, 'staging across checkpoints');
  await installed.close();
  await deleteStore(name);
}

async function checkSeeding() {
  const name = STORE + '-seed';
  const open = () => mountPersistent(new MemFS(), '/p', { name });
  const original = await open();
  original.fs.symlinkSync('user', '/p/link');
  original.fs.mkdirSync('/p/user');
  original.fs.symlinkSync('user', '/p/redirect');
  original.fs.addFile('/p/blocked', enc.encode('user'));
  original.fs.addFile('/p/hard', enc.encode('user'));
  await original.close();
  const bundle = await mountPersistent(new MemFS(), '/b', { name: name + '-bundle' });
  bundle.fs.symlinkSync('bundle', '/b/link');
  bundle.fs.addFile('/b/new', enc.encode('new'));
  bundle.fs.linkSync('/b/new', '/b/hard');
  bundle.fs.addFile('/b/blocked/child', enc.encode('child'));
  bundle.fs.mkdirSync('/b/redirect/sub', { recursive: true });
  bundle.fs.symlinkSync('elsewhere', '/b/redirect/link');
  const seeded = await open();
  addTar(seeded.fs, bundle.exportTar(), '/p');
  seeded.fs.addFile('/p/blocked/file', enc.encode('file'));
  await bundle.close();
  await seeded.close();
  const saved = await open();
  const fs = saved.fs;
  check(fs.readlinkSync('/p/link') === 'user' && fs.statSync('/p/hard').size === 4 &&
    fs.statSync('/p/blocked').isFile() && !fs.readdirSync('/p/user').length &&
    fs.statSync('/p/new').nlink === 1, 'bundle displaced or followed a saved name');
  await saved.close();
  await deleteStore(name);
  await deleteStore(name + '-bundle');
}

async function checkSuperblock() {
  const name = STORE + '-format';
  const first = await mountPersistent(new MemFS(), '/p', { name });
  first.fs.addFile('/p/data', enc.encode('saved'));
  await first.flush();
  const tx = first.db.transaction('meta', 'readwrite');
  tx.objectStore('meta').delete('super');
  await new Promise((resolve, reject) => { tx.oncomplete = resolve; tx.onabort = reject; });
  await first.close();
  const second = await mountPersistent(new MemFS(), '/p', { name });
  check(!second.persistent && /missing superblock/.test(second.reason), 'missing superblock reset the store');
  await second.close();
  await deleteStore(name);
}

async function stepVerify() {
  const expected = await (await fetch(q.get('expected'))).json();
  const fs = new MemFS();
  const m = await mountPersistent(fs, '/p', { name: STORE });
  check(m.persistent, `persistent: ${m.reason}`);
  const got = await snapshot(fs, '/p');
  for (const [path, want] of Object.entries(expected)) {
    const have = got[path];
    if (!check(have !== undefined, `${path} missing`)) continue;
    for (const k of Object.keys(want)) {
      // A read updates the access time in memory only.
      if (k === 'atimeNs') continue;
      check(have[k] === want[k], `${path} ${k}: ${have[k]} != ${want[k]}`);
    }
  }
  for (const path of Object.keys(got)) check(path in expected, `${path} not expected`);
  check(fs.statSync('/p/depot/old.toml').ino === fs.statSync('/p/depot/hard.toml').ino, 'hard link identity');
  check(fs.statSync('/p/depot/artifacts/def/tool-link').mode === 0o100755, 'link through links, executable bit');

  // A second session while this one holds the store.
  const fs2 = new MemFS();
  const m2 = await mountPersistent(fs2, '/p', { name: STORE });
  check(!m2.persistent && /another/.test(m2.reason), `second session: ${m2.persistent} ${m2.reason}`);
  check(fs2.readdirSync('/p/home').includes('big'), 'second session reads the stored tree');
  for (const op of ['flush', 'clear'])
    await m2[op]().then(() => check(false, 'private ' + op + ' succeeded'), () => {});
  check(fs2.readdirSync('/p').includes('home'), 'private clear modified the live tree');
  await m2.close();

  // ENOSPC from the quota, not an exception in the host.
  m.quota = m.used + 1000;
  let code = null;
  const huge = fs.openSync('/p/home/huge', 'w');
  try { fs.writeSync(huge, new Uint8Array(5000)); } catch (e) { code = e.code; }
  fs.closeSync(huge);
  check(code === 'ENOSPC', `write past the quota: ${code}`);
  m.quota = null;

  const used = m.used;
  const fd = fs.openSync('/p/home/temporary', 'w');
  fs.writeSync(fd, new Uint8Array(100));
  fs.unlinkSync('/p/home/temporary');
  check(m.used === used + 100, 'unlinked descriptor still owns its bytes');
  fs.closeSync(fd);
  check(m.used === used, 'last close frees its bytes');
  fs.addFile('/p/home/notebooks/nb.jl', enc.encode('bundle update'));
  check(fs.statSync('/p/home/notebooks/nb.jl').size > 13, 'saved notebook wins over starter file');
  await m.flush();

  // An aborted snapshot cannot be followed by a delta that depends on it.
  const writeBatch = m.writeBatch;
  m.writeBatch = function (tx, batch) {
    writeBatch.call(this, tx, batch);
    throw new DOMException('test quota', 'QuotaExceededError');
  };
  fs.renameSync('/p/depot/packages/X/aBcDe', '/p/home/package');
  await m.flush().then(() => check(false, 'abort reported'), () => {});
  check(m.full && m.dirty.size > 0, 'quota abort retains the batch');
  m.writeBatch = writeBatch;
  const reader = new MemFS();
  const prior = await mountPersistent(reader, '/p', { name: STORE });
  check(reader.statSync('/p/depot/packages/X/aBcDe/Project.toml').isFile(), 'old tree after abort');
  await prior.close();
  await m.flush();
  check(!m.full && !m.dirty.size, 'retry after abort');

  // Export, then clear.
  const tar = m.exportTar();
  check(tar.length > 40 << 20, `export: ${tar.length} bytes`);
  await m.clear();
  check(fs.readdirSync('/p').length === 0, 'clear empties the mount');
  await m.close();
  const fs3 = new MemFS();
  const m3 = await mountPersistent(fs3, '/p', { name: STORE });
  check(fs3.readdirSync('/p').length === 0, 'clear empties the store');
  await m3.close();
  await deleteStore(STORE);
  await checkPublication();
  await checkSeeding();
  await checkSuperblock();
  result({ step, checked: Object.keys(expected).length, tar: tar.length });
}

// A depot-like tree: N files of sizes spread around B/N, ten per
// directory, with some links.
async function stepFill() {
  const files = Number(q.get('files')), total = Number(q.get('bytes'));
  await deleteStore(STORE).catch(() => {});
  const fs = new MemFS();
  const m = await mountPersistent(fs, '/p', { name: STORE, quota: 1e12, durability: q.get('durability') ?? 'strict' });
  const est0 = await navigator.storage.estimate();
  const mean = total / files;
  const t0 = performance.now();
  let written = 0, firstDurable = null;
  const pool = bytes(1 << 22, 9);
  for (let i = 0; i < files; i++) {
    const dir = `/p/packages/P${(i / 10) | 0}/src`;
    if (i % 10 === 0) fs.mkdirSync(dir, { recursive: true });
    const n = Math.max(1, Math.round(mean * (0.25 + 1.5 * ((i * 7919) % 1000) / 1000)));
    const fd = fs.openSync(`${dir}/f${i}.jl`, 'w', 0o644);
    for (let o = 0; o < n; o += pool.length) fs.writeSync(fd, pool, (i * 131) % 1024, Math.min(pool.length - 1024, n - o), o);
    fs.closeSync(fd);
    written += n;
    if (i % 100 === 0) fs.symlinkSync(`f${i}.jl`, `${dir}/l${i}`);
  }
  const tWritten = performance.now();
  await m.flush();
  const tDurable = performance.now();
  const est1 = await navigator.storage.estimate();
  const st = m.stats();
  await m.close();
  result({ step, files, written, msWrite: Math.round(tWritten - t0), msUntilDurable: Math.round(tDurable - tWritten),
    msTotal: Math.round(tDurable - t0), mbPerS: +(written / 1e6 / ((tDurable - t0) / 1000)).toFixed(1),
    usageBefore: est0.usage, usageAfter: est1.usage, usageDelta: est1.usage - est0.usage, batches: st.batches,
    storedBytes: st.written, contentBytes: st.bytes });
}

async function stepHydrate() {
  const fs = new MemFS();
  const t0 = performance.now();
  const m = await mountPersistent(fs, '/p', { name: STORE });
  const ms = performance.now() - t0;
  const st = m.stats();
  // A burst of small files and the delay until they are durable.
  const burst = `/p/burst-${Date.now()}`;
  fs.mkdirSync(burst);
  const small = bytes(2000, 7);
  const t1 = performance.now();
  for (let i = 0; i < 5000; i++) {
    const fd = fs.openSync(`${burst}/s${i}`, 'w');
    fs.writeSync(fd, small, 0, 200 + (i % 1800));
    fs.closeSync(fd);
  }
  const t2 = performance.now();
  await m.flush();
  const t3 = performance.now();
  const est = await navigator.storage.estimate();
  await m.close();
  result({ step, persistent: st.persistent, reason: st.reason, msMount: Math.round(ms), times: st.times, files: st.files, bytes: st.bytes,
    burst: { msWrite: Math.round(t2 - t1), msUntilDurable: Math.round(t3 - t2), batches: m.stats().batches },
    usage: est.usage, memory: performance.memory ? { usedJSHeap: performance.memory.usedJSHeapSize } : null });
  if (q.get('drop') === '1') await deleteStore(STORE);
}

// The cost per operation if each one waited for IndexedDB: N sequential
// get and put transactions; then a JSPI suspension per call around an
// already-resolved promise.
async function stepSuspend() {
  const N = 5000;
  await deleteStore('suspend-probe').catch(() => {});
  const db = await new Promise((resolve, reject) => {
    const r = indexedDB.open('suspend-probe', 1);
    r.onupgradeneeded = () => r.result.createObjectStore('s');
    r.onsuccess = () => resolve(r.result);
    r.onerror = () => reject(r.error);
  });
  const req = (r) => new Promise((resolve, reject) => { r.onsuccess = () => resolve(r.result); r.onerror = () => reject(r.error); });
  let t = performance.now();
  for (let i = 0; i < N; i++) {
    const tx = db.transaction('s', 'readwrite');
    await req(tx.objectStore('s').put(new Uint8Array(500), i));
  }
  const put = (performance.now() - t) / N;
  t = performance.now();
  for (let i = 0; i < N; i++) await req(db.transaction('s').objectStore('s').get(i));
  const get = (performance.now() - t) / N;

  // (module (import "h" "f" (func $f (result i32))) (func (export "run") (param i32) (result i32)
  //   (local i32) (loop (local.set 1 (i32.add (local.get 1) (call $f)))
  //     (br_if 0 (local.tee 0 (i32.sub (local.get 0) (i32.const 1))))) (local.get 1)))
  const wasm = new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0, 1, 10, 2, 96, 0, 1, 127, 96, 1, 127, 1, 127, 2, 7, 1, 1, 104,
    1, 102, 0, 0, 3, 2, 1, 1, 7, 7, 1, 3, 114, 117, 110, 0, 1, 10, 27, 1, 25, 1, 1, 127, 3, 64, 32, 1, 16, 0, 106, 33,
    1, 32, 0, 65, 1, 107, 34, 0, 13, 0, 11, 32, 1, 11]);
  const mod = await WebAssembly.compile(wasm);
  let jspi = null, plain = null, jspiGet = null;
  {
    const inst = await WebAssembly.instantiate(mod, { h: { f: () => 1 } });
    t = performance.now();
    inst.exports.run(N * 100);
    plain = (performance.now() - t) / (N * 100);
  }
  if (typeof WebAssembly.Suspending === 'function') {
    const inst = await WebAssembly.instantiate(mod, { h: { f: new WebAssembly.Suspending(() => Promise.resolve(1)) } });
    const run = WebAssembly.promising(inst.exports.run);
    t = performance.now();
    await run(N);
    jspi = (performance.now() - t) / N;
    let i = 0;
    const read = async () => (await req(db.transaction('s').objectStore('s').get(i++))).length;
    const io = await WebAssembly.instantiate(mod, { h: { f: new WebAssembly.Suspending(read) } });
    t = performance.now();
    check(await WebAssembly.promising(io.exports.run)(N) === N * 500, 'JSPI reads');
    jspiGet = (performance.now() - t) / N;
  }
  db.close();
  await deleteStore('suspend-probe');
  result({ step, jspiGet, msPerPutTransaction: +put.toFixed(3), msPerGetTransaction: +get.toFixed(3),
    msPerJspiSuspension: jspi === null ? null : +jspi.toFixed(4), msPerPlainImportCall: +plain.toFixed(6),
    estimateFor5000Files: `${Math.round(5000 * 3 * get)} ms of reads + ${Math.round(5000 * put)} ms of writes if each open, write and close waited` });
}

// OPFS: 5000 small files created, written, flushed and closed through
// synchronous access handles, then read back.
async function stepOpfs() {
  if (!inWorker) throw new Error('synchronous access handles need a worker');
  const root = await navigator.storage.getDirectory();
  await root.removeEntry('bench', { recursive: true }).catch(() => {});
  const dir = await root.getDirectoryHandle('bench', { create: true });
  const small = bytes(2000, 7);
  const N = 5000;
  let t = performance.now();
  for (let i = 0; i < N; i++) {
    const fh = await dir.getFileHandle(`s${i}`, { create: true });
    const h = await fh.createSyncAccessHandle();
    h.write(small.subarray(0, 200 + (i % 1800)), { at: 0 });
    h.flush();
    h.close();
  }
  const write = performance.now() - t;
  t = performance.now();
  let n = 0;
  for (let i = 0; i < N; i++) {
    const h = await (await dir.getFileHandle(`s${i}`)).createSyncAccessHandle();
    const b = new Uint8Array(h.getSize());
    n += h.read(b, { at: 0 });
    h.close();
  }
  const read = performance.now() - t;
  t = performance.now();
  const h = await (await dir.getFileHandle('s0')).createSyncAccessHandle();
  for (let i = 0; i < N; i++) h.write(small.subarray(0, 64), { at: (i * 64) % 4096 });
  h.flush();
  h.close();
  const syncWrites = performance.now() - t;
  await root.removeEntry('bench', { recursive: true });
  result({ step, files: N, msCreateWriteFlushClose: Math.round(write), msOpenRead: Math.round(read), bytesRead: n,
    msPerSyncWriteOnOpenHandle: +(syncWrites / N).toFixed(4) });
}

// A guest with one page of memory and an empty _start.
async function stepClient() {
  const { connectStore } = await import('../../web-store.mjs');
  const { boot } = await import('../../web-run.mjs');
  const { PersistentMount } = await import('../../idbfs.mjs');
  const bytes = [0,97,115,109,1,0,0,0, 1,4,1,96,0,0, 3,2,1,0, 5,3,1,0,1,
    7,19,2,6,109,101,109,111,114,121,2,0,6,95,115,116,97,114,116,0,0, 10,4,1,2,0,11];
  const module = URL.createObjectURL(new Blob([new Uint8Array(bytes)], { type: 'application/wasm' }));
  const a = { path: '/first', name: STORE + '-first', idleMs: 60000 };
  const b = { path: '/second', name: STORE + '-second' };
  const config = { module, args: ['empty'], persist: [a, b], files: [{ path: '/first/keep', text: 'data' }] };
  const owner = await mountPersistent(new MemFS(), b.path, b);
  const worker = new Worker(new URL('../../web-worker.mjs', import.meta.url), { type: 'module' });
  const client = connectStore(worker);
  const done = new Promise((resolve, reject) => {
    worker.onmessage = ({ data }) => {
      if (data.type === 'error') reject(new Error(data.message));
      if (data.type === 'exit') resolve(data.code);
    };
    worker.onerror = reject;
  });
  // Queue requests before guest exit. A private mount must prevent clear
  // from removing files even from the first, writable mount.
  const calls = [client.flush(), client.clear()].map((p) => p.then(() => false, (e) => /another tab/.test(e)));
  worker.postMessage({ type: 'start', config });
  check(await done === 0, 'private session exit');
  check((await Promise.all(calls)).every(Boolean), 'worker refused save and clear');
  worker.terminate();
  await owner.close();
  const first = await mountPersistent(new MemFS(), a.path, a);
  check(first.fs.readdirSync(a.path).includes('keep'), 'clear preflight');
  await first.close();

  const tree = { ...a, name: STORE + '-seed', temporary: '/tmp', seed: { path: '/opt/app', name: 'v1' } };
  const seed = async (quota) => {
    const { run, fs } = await boot({ ...config, persist: [{ ...tree, quota }], files: [
      { path: '/opt/app/env/project', text: 'data' }, { path: '/opt/app/env/manifest', text: 'versions' },
    ] }, () => {});
    await run.done;
    return fs;
  };
  await seed(5).then(() => check(false, 'seed exceeded quota'),
    e => check(e.code === 'ENOSPC', 'unexpected seed error'));
  const seeded = await seed();
  check(seeded.readlinkSync('/opt/app') === '/first/v1', 'wrong seed target');
  check(seeded.statSync('/opt/app/env/manifest').size === 8, 'partial seed survived quota failure');
  const edit = new MemFS();
  const writable = await mountPersistent(edit, tree.path, tree);
  edit.unlinkSync('/first/v1/env/manifest');
  edit.closeSync(edit.openSync('/first/v1/env/project', 'w'));
  await writable.close();
  const reopened = await seed();
  check(reopened.readdirSync('/opt/app/env').join() === 'project', 'deleted seed file restored');
  check(reopened.statSync('/opt/app/env/project').size === 0, 'edited seed file replaced');
  await deleteStore(tree.name);

  const final = { ...a, name: STORE + '-final' };
  const writeBatch = PersistentMount.prototype.writeBatch;
  try {
    PersistentMount.prototype.writeBatch = () => { throw new Error('injected final failure'); };
    const { run } = await boot({ ...config, persist: [final], files: [{ path: '/first/lost', text: 'data' }] }, () => {});
    await run.done.then(() => check(false, 'guest exit hid final failure'),
      (e) => check(/injected final failure/.test(e.message), 'unexpected final error'));
  } finally {
    PersistentMount.prototype.writeBatch = writeBatch;
    URL.revokeObjectURL(module);
  }
  await deleteStore(a.name);
  await deleteStore(b.name);
  await deleteStore(final.name);
  result({ step });
}

async function main() {
  const steps = { client: stepClient, write: stepWrite, verify: stepVerify, fill: stepFill, hydrate: stepHydrate,
    suspend: stepSuspend, opfs: stepOpfs };
  try {
    await steps[step]();
    if (q.has('linger')) await new Promise((r) => setTimeout(r, 1000 * Number(q.get('linger'))));
  } catch (e) {
    failures++;
    await log(`FAIL ${step}: ${e?.stack ?? e}`);
  }
  return failures === 0 ? 0 : 1;
}

const report = (code) => (q.get('kill') === '1' && code === 0 ? post('/kill', '') : post('/done', JSON.stringify({ code })));
if (inWorker) {
  main().then((code) => postMessage(code));
} else if ((q.get('where') ?? 'worker') === 'worker') {
  if (q.get('persist') === '1') await log('persist granted ' + await navigator.storage.persist());
  const w = new Worker(import.meta.url, { type: 'module', name: location.search });
  w.onmessage = (e) => report(e.data);
  w.onerror = (e) => { log(`worker error: ${e.message}`); post('/done', JSON.stringify({ code: 1 })); };
} else {
  main().then(report);
}
