// This file is a part of Julia. License is MIT: https://julialang.org/license

// WASI preview1 at both widths over the descriptor table of kernel.mjs. File
// system calls go to `sys.fs`, which has the shape of Node's synchronous `fs`
// API (a browser host supplies its own). The memory64 libc appends `_wasm64`
// to every import name; arguments that are 64-bit in both widths
// (timestamps, offsets, rights) are BigInt in both.
//
// Paths. A directory descriptor has a root, the host directory of the
// preopen it came from, and remembers its own host name and identity
// (device and inode). Before a path is resolved relative to it, that name
// is checked again: every component below the root must still be a
// directory, not a link, and the last must still be the descriptor's own
// directory. For the working directory we recover the new name from the
// retained directory when possible. Other moved descriptors fail with
// ESTALE. A path is then resolved component by
// component without leaving the root: `..` stops at it and symbolic links
// are followed only to targets inside it (resolveIn). A root of "/" contains
// everything: its paths go to the host as they are, after the identity
// check. The checks and the operation that uses their result are separate
// host calls: a component replaced by a symbolic link in between, by
// another process, is not caught.
//
// Waiting. fd_read, sock_recv and poll_oneoff wait only when they must: each
// is a small WebAssembly function (trampoline) that first calls a plain
// import, which completes the call if it need not wait, and only otherwise
// calls a suspending import (JSPI), which needs a suspendable entry. A
// poll_oneoff that must wait for clocks only, called where the module cannot
// be suspended, sleeps synchronously instead (sys.sleepSync) if the host has
// that; any other wait there fails as JSPI makes it (SuspendError). fd_write
// never waits (a write in blocking mode is taken whole). Around the
// suspending call the trampoline saves and restores the module's linear
// stack pointer (its exported global __stack_pointer, if it exports it),
// which other executions may move while this one is suspended. A wait that
// starts with an interrupt pending, or during which one is delivered, ends
// with EINTR.

import { E, FT, POLL, SIG, Desc, ExitStatus, errnoOf, unsigned, byteString, stringBytes, byteText, environmentBytes } from './kernel.mjs';

// File offsets are kept as Numbers: an offset or size past 2^53 - 1 is
// refused with `errno` rather than rounded.
const MAX_OFFSET = BigInt(Number.MAX_SAFE_INTEGER);
const offset = (v, errno) => {
  const o = BigInt.asUintN(64, BigInt(v));
  return o > MAX_OFFSET ? -errno : Number(o);
};
// The position `delta` (an i64) from `base`, or -errno.
export const seekTo = (base, delta) => {
  const p = BigInt(base) + BigInt.asIntN(64, BigInt(delta));
  if (p < 0n) return -E.INVAL;
  return p > MAX_OFFSET ? -E.OVERFLOW : Number(p);
};

const RIGHTS_ALL = 0x1fffffffn;
const R_READ = 1n << 1n;
const R_WRITE = 1n << 6n;
const R_READDIR = 1n << 14n;

const O = { CREAT: 1, DIRECTORY: 2, EXCL: 4, TRUNC: 8 };
const FDF = { APPEND: 1, DSYNC: 2, NONBLOCK: 4, RSYNC: 8, SYNC: 16 };

function filetypeOf(st) {
  if (st.isFile()) return FT.FILE;
  if (st.isDirectory()) return FT.DIR;
  if (st.isSymbolicLink()) return FT.SYMLINK;
  if (st.isCharacterDevice()) return FT.CHAR;
  if (st.isBlockDevice()) return FT.BLOCK;
  if (st.isSocket()) return FT.STREAM;
  return FT.UNKNOWN;
}

// A file or directory opened by path_open (or a preopened directory).
export class FileDesc extends Desc {
  // id: {dev, ino} of the open file; rootId: that of `root`.
  constructor(sys, nfd, path, filetype, root = '/', id = null, rootId = null) {
    super(1 /* KIND.FILE */, filetype);
    this.sys = sys;
    this.nfd = nfd;
    this.path = path;
    this.root = root;
    this.id = id;
    this.rootId = rootId ?? id;
    this.pos = 0;
    this.entries = null;
    // Whether the host descriptor was opened with O_APPEND: the append flag
    // can also be set later, which the host descriptor does not carry.
    this.nativeAppend = false;
  }
  read(u8) {
    if (!this.canRead) return -E.BADF;
    if (this.filetype === FT.DIR) return -E.ISDIR;
    try {
      const n = this.sys.fs.readSync(this.nfd, u8, 0, u8.length, this.pos);
      this.pos += n;
      return n;
    } catch (e) { return -errnoOf(e); }
  }
  write(u8) {
    if (!this.canWrite) return -E.BADF;
    try {
      if (this.append) {
        const end = this.nativeAppend ? null : Number(this.sys.fs.fstatSync(this.nfd).size);
        const n = this.sys.fs.writeSync(this.nfd, u8, 0, u8.length, end);
        this.pos = Number(this.sys.fs.fstatSync(this.nfd).size);
        return n;
      }
      const n = this.sys.fs.writeSync(this.nfd, u8, 0, u8.length, this.pos);
      this.pos += n;
      return n;
    } catch (e) { return -errnoOf(e); }
  }
  pread(u8, pos) {
    try { return this.sys.fs.readSync(this.nfd, u8, 0, u8.length, pos); } catch (e) { return -errnoOf(e); }
  }
  pwrite(u8, pos) {
    try { return this.sys.fs.writeSync(this.nfd, u8, 0, u8.length, pos); } catch (e) { return -errnoOf(e); }
  }
  seek(offset, whence) {
    let base;
    if (whence === 0) base = 0;
    else if (whence === 1) base = this.pos;
    else if (whence === 2) {
      try { base = Number(this.sys.fs.fstatSync(this.nfd).size); } catch (e) { return -errnoOf(e); }
    } else return -E.INVAL;
    const p = seekTo(base, offset);
    if (p < 0) return p;
    this.pos = p;
    return 0;
  }
  stat() { return this.sys.fs.fstatSync(this.nfd, { bigint: true }); }
  poll() { return POLL.IN | POLL.OUT; }
  release() {
    if (this.nfd !== null) try { this.sys.fs.closeSync(this.nfd); } catch {}
  }
}

// Guest paths stay byte strings until they reach the backing filesystem.
export function byteFileSystem(fs, encode) {
  const view = Object.create(fs);
  for (const name of ['openSync', 'statSync', 'lstatSync', 'chmodSync', 'lchmodSync', 'chownSync',
    'lchownSync', 'accessSync', 'statfsSync', 'mkdirSync', 'rmdirSync', 'unlinkSync',
    'utimesSync', 'lutimesSync', 'readdirSync', 'readlinkSync']) {
    if (typeof fs[name] === 'function')
      view[name] = (path, ...args) => fs[name](encode(path), ...args);
  }
  for (const name of ['renameSync', 'linkSync', 'symlinkSync'])
    view[name] = (from, to) => fs[name](encode(from), encode(to));
  return view;
}

const MAX_LINKS = 40;
const parts = (p) => p.split('/').filter((c) => c !== '' && c !== '.');
const joinRoot = (root, cur) => {
  if (cur.length === 0) return root;
  return (root === '/' ? '/' : `${root}/`) + cur.join('/');
};
const inside = (root, p) => root === '/' || p === root || p.startsWith(`${root}/`);

// The host path of `rel` below the host directory `base`, which is `root`
// or inside it, or -errno. Every component is looked up; a symbolic link is
// followed (the last component's only with `follow`, or when `rel` ends with
// "/"), to a relative target from its directory and to an absolute target
// only inside `root`; `..` never goes above `root`. Escaping gives
// -E.PERM. A missing last component is allowed (it may be created).
export function resolveIn(fs, root, base, rel, follow) {
  const slash = rel.endsWith('/') && parts(rel).length > 0;
  if (slash) follow = true;
  if (root === '/') {
    if (rel.startsWith('/')) return -E.PERM;
    if (rel === '' || rel === '.') return base;
    return (base.endsWith('/') ? base : `${base}/`) + rel;
  }
  if (!inside(root, base)) return -E.PERM;
  if (rel.startsWith('/')) return -E.PERM;
  let cur = parts(base.slice(root.length));
  let queue = parts(rel);
  let links = 0;
  while (queue.length > 0) {
    const c = queue.shift();
    if (c === '..') {
      if (cur.length === 0) return -E.PERM;
      cur.pop();
      continue;
    }
    const last = queue.length === 0;
    if (last && !follow) { cur.push(c); break; }
    const p = joinRoot(root, [...cur, c]);
    let st;
    try { st = fs.lstatSync(p); } catch (e) {
      if (last && e.code === 'ENOENT') { cur.push(c); break; }
      return -errnoOf(e);
    }
    if (st.isSymbolicLink()) {
      if (++links > MAX_LINKS) return -E.LOOP;
      let target;
      try { target = byteString(fs.readlinkSync(p, { encoding: 'buffer' })); } catch (e) { return -errnoOf(e); }
      if (target.startsWith('/')) {
        if (!inside(root, target)) return -E.PERM;
        cur = [];
        queue = parts(target.slice(root === '/' ? 0 : root.length)).concat(queue);
      } else {
        queue = parts(target).concat(queue);
      }
      continue;
    }
    if (!last && !st.isDirectory()) return -E.NOTDIR;
    cur.push(c);
  }
  return joinRoot(root, cur) + (slash ? '/' : '');
}

const sameFile = (st, id) => id !== null && st.dev === id.dev && st.ino === id.ino;
export const fileId = (st) => ({ dev: st.dev, ino: st.ino });

// Whether directory descriptor d's host name still names d inside its
// root: 0, or -errno (-E.STALE when it names something else).
export function checkBase(fs, d) {
  try {
    const B = { bigint: true };
    if (d.root === '/') return sameFile(fs.statSync(d.path, B), d.id) ? 0 : -E.STALE;
    if (!inside(d.root, d.path)) return -E.PERM;
    let p = d.root;
    let st = fs.lstatSync(p, B);
    if (!st.isDirectory() || !sameFile(st, d.rootId)) return -E.STALE;
    for (const c of parts(d.path.slice(d.root.length))) {
      p = joinRoot(p, [c]);
      st = fs.lstatSync(p, B);
      if (!st.isDirectory()) return -E.STALE;
    }
    return sameFile(st, d.id) ? 0 : -E.STALE;
  } catch (e) {
    return e.code === 'ENOENT' || e.code === 'ENOTDIR' ? -E.STALE : -errnoOf(e);
  }
}

// The working directory keeps its original preopen when it moves. Refresh
// the pathname only after checking that it still names the retained inode.
function cwdHostPath(sys, d) {
  try {
    const path = sys.directoryPath?.(d.nfd, false, d.path) ?? d.path;
    const valid = checkBase(sys.fs, { ...d, path });
    if (valid < 0) return valid === -E.STALE ? -E.NOENT : valid;
    d.path = path;
    return path;
  } catch (e) { return -errnoOf(e); }
}

export function cwdGuestPath(sys, d) {
  try { if (d.stat().nlink === 0n) return -E.NOENT; } catch (e) { return -errnoOf(e); }
  const base = cwdHostPath(sys, d);
  if (typeof base === 'number') return base;
  return pathInMount(d, base);
}

export const pathInMount = (d, path) => joinRoot(d.mount.guest, parts(path.slice(d.root.length)));

const isDot = (rel) => rel.length > 0 && !rel.startsWith('/') && parts(rel).length === 0;

export function detachedDot(d, rel) {
  return d instanceof FileDesc && d.cwd && isDot(rel) && d.stat().nlink === 0n;
}

export function resolvePathAt(sys, d, rel, follow) {
  if (!(d instanceof FileDesc)) return -E.BADF;
  if (d.filetype !== FT.DIR) return -E.NOTDIR;
  let base = d.path;
  if (d.cwd) {
    if (rel.startsWith('/')) return -E.PERM;
    try {
      if (d.stat().nlink === 0n) {
        const components = parts(rel);
        if (components.shift() !== '..') return -E.NOENT;
        if (d.path === d.root && d.root !== '/') return -E.PERM;
        base = sys.directoryPath?.(d.nfd, true);
        if (base == null) return -E.NOENT;
        if (!inside(d.root, base)) return -E.PERM;
        const root = checkBase(sys.fs, d.mount.desc);
        if (root < 0) return root;
        rel = components.join('/') + (rel.endsWith('/') ? '/' : '');
        if (components.length === 0) rel = '.';
      } else {
        base = cwdHostPath(sys, d);
        if (typeof base === 'number') return base;
        const guest = pathInMount(d, base);
        const nested = guestPreopen(d.cwd, joinRoot(guest, [rel]));
        if (nested !== null && nested.desc !== d.mount.desc && inside(d.mount.guest, nested.desc.mount.guest))
          return resolvePathAt(sys, nested.desc, nested.rel, follow);
      }
    } catch (e) { return -errnoOf(e); }
  } else {
    const valid = checkBase(sys.fs, d);
    if (valid < 0) return valid;
  }
  const path = resolveIn(sys.fs, d.root, base, rel, follow);
  return typeof path === 'number' ? path : { desc: d, path };
}

// The host path of `rel` relative to directory descriptor `d`, or -errno.
export function resolveAt(sys, d, rel, follow) {
  const result = resolvePathAt(sys, d, rel, follow);
  return typeof result === 'number' ? result : result.path;
}

// The preopen holding the absolute path `guest` of the module's file name
// space (the one with the longest matching name): {desc, rel}, or null.
export function guestPreopen(kernel, guest) {
  if (!guest.startsWith('/')) return null;
  for (const { guest: name, desc } of kernel.preopens) {
    const prefix = name.endsWith('/') ? name : `${name}/`;
    if (guest !== name && !guest.startsWith(prefix)) continue;
    return { desc, rel: guest.slice(prefix.length) || '.' };
  }
  return null;
}

// The host path of the absolute path `guest`, or -errno.
export function resolveGuest(kernel, sys, guest, follow) {
  if (!guest.startsWith('/')) return -E.INVAL;
  const p = guestPreopen(kernel, guest);
  return p === null ? -E.NOENT : resolveAt(sys, p.desc, p.rel, follow);
}

// Opens `rel` relative to directory descriptor `d`. o: {read, write, creat,
// excl, trunc, directory, append, nonblock, sync, dsync, follow}. Returns
// the new FileDesc or -errno; `mode` applies to a file it creates.
export function openAt(sys, d, rel, o, mode) {
  // An exclusive create never follows a link in the last component.
  const follow = o.follow && !(o.creat && o.excl);
  let detached;
  try { detached = detachedDot(d, rel); } catch (e) { return -errnoOf(e); }
  const target = detached ? { desc: d, path: d.path } : resolvePathAt(sys, d, rel, follow);
  if (typeof target === 'number') return target;
  const { desc, path } = target;
  const C = sys.fs.constants;
  let flags = o.write ? (o.read ? C.O_RDWR : C.O_WRONLY) : C.O_RDONLY;
  if (o.creat) flags |= C.O_CREAT;
  if (o.excl) flags |= C.O_EXCL;
  if (o.trunc) flags |= C.O_TRUNC;
  if (o.directory) flags |= C.O_DIRECTORY;
  if (o.append) flags |= C.O_APPEND;
  if (o.sync) flags |= C.O_SYNC;
  if (o.dsync) flags |= C.O_DSYNC;
  if (!follow) flags |= C.O_NOFOLLOW;
  let nfd;
  try {
    if (detached) {
      if (o.creat && o.excl) return -E.EXIST;
      if (o.creat || o.write) return -E.ISDIR;
      if (!sys.openDirectoryFd) return d;
      nfd = sys.openDirectoryFd(d.nfd, flags);
    } else {
      nfd = o.search && sys.openSearchDirectory ? sys.openSearchDirectory(path) : sys.fs.openSync(path, flags, mode);
    }
  } catch (e) { return -errnoOf(e); }
  let st;
  try { st = sys.fs.fstatSync(nfd, { bigint: true }); } catch (e) {
    try { sys.fs.closeSync(nfd); } catch {}
    return -errnoOf(e);
  }
  const f = new FileDesc(sys, nfd, path.endsWith('/') && path !== '/' ? path.slice(0, -1) : path, filetypeOf(st),
    desc.root, fileId(st), desc.rootId);
  f.mount = desc.mount;
  f.canRead = o.read || !o.write;
  f.canWrite = o.write;
  f.append = o.append;
  f.nativeAppend = o.append;
  f.nonblock = o.nonblock;
  return f;
}

// Seconds as a double from nanoseconds (BigInt), keeping what a double can
// hold of the fraction.
const seconds = (ns) => Number(ns / 1000000000n) + Number(ns % 1000000000n) / 1e9;

// Signatures of the imports that may wait, by width (I32 0x7f, I64 0x7e).
const WAITING = {
  fd_read: [[0x7f, 0x7f, 0x7f, 0x7f], [0x7f, 0x7e, 0x7e, 0x7e]],
  sock_recv: [[0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f], [0x7f, 0x7e, 0x7e, 0x7f, 0x7e, 0x7e]],
  poll_oneoff: [[0x7f, 0x7f, 0x7f, 0x7f], [0x7e, 0x7e, 0x7e, 0x7e]],
};
// What a plain import returns when the call must wait.
const MUST_WAIT = -1;

const leb = (n) => { const o = []; do { let b = n & 0x7f; n >>>= 7; if (n) b |= 0x80; o.push(b); } while (n); return o; };
const name = (s) => [...leb(s.length), ...new TextEncoder().encode(s)];
const section = (id, body) => [id, ...leb(body.length), ...body];
const vec = (items) => [...leb(items.length), ...items.flat()];

// A module exporting f(params) -> i32: r = now(params); if r is not
// MUST_WAIT, returns it; otherwise sp = sp_get(), r = wait(params),
// sp_set(sp), and returns r. With `sync`, an exception thrown by the call
// of wait (a SuspendError where the caller cannot be suspended) is caught
// and sync(params) is called; if that also returns MUST_WAIT the exception
// is thrown again. `sp` is the type of the stack pointer (I32 or I64).
function trampoline(params, sync, sp) {
  const I32 = 0x7f, EXNREF = 0x69;
  const type = [0x60, ...vec(params.map((t) => [t])), 1, I32];
  const types = [type, [0x60, 0, 1, sp], [0x60, 1, sp, 0]];
  const names = ['now', 'wait', ...(sync ? ['sync'] : []), 'sp_get', 'sp_set'];
  const typeOf = { sp_get: 1, sp_set: 2 };
  const imports = names.map((n) => [...name('t'), ...name(n), 0x00, typeOf[n] ?? 0]);
  const GET = names.length - 2, SET = names.length - 1;
  const args = params.flatMap((_, i) => [0x20, ...leb(i)]);
  const R = params.length, X = params.length + 1, SP = params.length + (sync ? 2 : 1);
  const isNow = [...args, 0x10, 0, 0x22, ...leb(R), 0x41, 0x7f, 0x47];
  let wait = [...args, 0x10, 1];
  if (sync) {
    wait = [
      0x02, I32,
      0x02, EXNREF,
      0x1f, I32, 1, 0x03, 0, ...args, 0x10, 1, 0x0b,
      0x0c, 1,
      0x0b,
      0x21, ...leb(X),
      ...args, 0x10, 2, 0x22, ...leb(R), 0x41, 0x7f, 0x47,
      0x04, 0x40, 0x20, ...leb(R), 0x0f, 0x0b,
      0x20, ...leb(X), 0x0a,
      0x0b,
    ];
  }
  const saved = [0x10, ...leb(GET), 0x21, ...leb(SP), ...wait,
    0x21, ...leb(R), 0x20, ...leb(SP), 0x10, ...leb(SET), 0x20, ...leb(R)];
  const code = [...vec([[1, I32], ...(sync ? [[1, EXNREF]] : []), [1, sp]]),
    ...isNow, 0x04, I32, 0x20, ...leb(R), 0x05, ...saved, 0x0b, 0x0b];
  return new WebAssembly.Module(new Uint8Array([0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...section(1, vec(types)),
    ...section(2, vec(imports)),
    ...section(3, vec([[0]])),
    ...section(7, vec([[...name('f'), 0x00, imports.length]])),
    ...section(10, vec([[...leb(code.length), ...code]]))]));
}

// stackPointer() is the module's exported __stack_pointer global, or null.
export function wasi({ mem, kernel, sys, args, env, stackPointer = () => null, preopenStart = 3 }) {
  const realtimeNs = sys.realtimeNs ?? (() => BigInt(Date.now()) * 1000000n);
  const k = kernel;
  const n = unsigned;
  const enc = new TextEncoder();
  const argv = args.map((a) => typeof a === 'string' ? byteText(a) : byteString(a));
  const envv = environmentBytes(env);

  const strings = (entries) => {
    const list = entries.map((s) => stringBytes(s + '\0'));
    return {
      sizes(countp, sizep) {
        mem.setSize(countp, list.length);
        mem.setSize(sizep, list.reduce((s, b) => s + b.length, 0));
        return E.SUCCESS;
      },
      get(ptrs, buf) {
        let p = n(buf);
        list.forEach((b, i) => { mem.setSize(n(ptrs) + i * mem.S, p); mem.u8.set(b, p); p += b.length; });
        return E.SUCCESS;
      },
    };
  };
  const a = strings(argv), e = strings(envv);

  const desc = (fd) => k.get(n(fd));
  const fileDesc = (fd) => { const d = desc(fd); return d instanceof FileDesc ? d : null; };
  // The host path of a path argument, or -errno.
  const pathOf = (fd, p, len, follow) => {
    const d = desc(fd);
    if (!d) return -E.BADF;
    return resolveAt(sys, d, mem.path(p, len), follow);
  };
  const guard = (f) => { try { return f(); } catch (err) { return errnoOf(err); } };
  // Runs f(path) for a resolved path argument.
  const onPath = (fd, p, len, follow, f) => {
    const path = pathOf(fd, p, len, follow);
    return typeof path === 'number' ? -path : guard(() => f(path));
  };

  const writeFilestat = (out, st, filetype) => {
    const p = n(out);
    mem.setU64(p, st ? st.dev : 0n);
    mem.setU64(p + 8, st ? st.ino : 0n);
    mem.setU8(p + 16, st ? filetypeOf(st) : filetype);
    mem.setU64(p + 24, st ? st.nlink : 1n);
    mem.setU64(p + 32, st ? st.size : 0n);
    mem.setU64(p + 40, st ? st.atimeNs : 0n);
    mem.setU64(p + 48, st ? st.mtimeNs : 0n);
    mem.setU64(p + 56, st ? st.ctimeNs : 0n);
  };

  const times = (atim, mtim, flags, current) => {
    const now = BigInt(Date.now()) * 1000000n;
    const at = flags & 2 ? now : flags & 1 ? atim : current?.atimeNs;
    const mt = flags & 8 ? now : flags & 4 ? mtim : current?.mtimeNs;
    return [seconds(BigInt(at)), seconds(BigInt(mt))];
  };

  // Gathers or scatters through an iovec array, one call per buffer, stopping
  // at the first short transfer.
  const transfer = (iovs, count, step) => {
    let total = 0;
    for (const [ptr, len] of mem.iovecs(iovs, count)) {
      if (len === 0) continue;
      const r = step(mem.bytes(ptr, len), total);
      if (r < 0) return total > 0 ? total : r;
      total += r;
      if (r < len) break;
    }
    return total;
  };

  // One attempt at a read into iovs; -E.AGAIN if nothing is there yet.
  const readOnce = (d, iovs, count) => {
    const bufs = mem.iovecs(iovs, count);
    const want = bufs.reduce((s, [, len]) => s + len, 0);
    if (want === 0) return 0;
    if (bufs.length === 1) return d.read(mem.bytes(bufs[0][0], bufs[0][1]));
    const tmp = new Uint8Array(want);
    const r = d.read(tmp);
    if (r <= 0) return r;
    let off = 0;
    for (const [ptr, len] of bufs) {
      if (off >= r) break;
      const take = Math.min(len, r - off);
      mem.u8.set(tmp.subarray(off, off + take), ptr);
      off += take;
    }
    return r;
  };
  // Whether a read of d that found nothing must wait (blocking mode).
  const blocks = (d) => !d.nonblock && !(d instanceof FileDesc);

  const writev = (d, iovs, count, all) => {
    const bufs = mem.iovecs(iovs, count);
    if (bufs.length === 1) return d.write(mem.bytes(...bufs[0]), all);
    const parts = bufs.map(([ptr, len]) => mem.bytes(ptr, len));
    const total = parts.reduce((s, b) => s + b.length, 0);
    const tmp = new Uint8Array(total);
    let off = 0;
    for (const b of parts) { tmp.set(b, off); off += b.length; }
    return d.write(tmp, all);
  };

  // A write that fails with EPIPE raises SIGPIPE in the module first.
  const brokenPipe = (r) => {
    if (r === -E.PIPE) k.raise(SIG.PIPE);
    return r;
  };

  const finish = (r, out) => {
    if (r < 0) return -r;
    mem.setSize(out, r);
    return E.SUCCESS;
  };

  const calls = {
    args_sizes_get: a.sizes, args_get: a.get,
    environ_sizes_get: e.sizes, environ_get: e.get,

    clock_res_get(id, out) { mem.setU64(out, id === 0 ? 1000n : 1n); return E.SUCCESS; },
    clock_time_get(id, precision, out) {
      let t;
      if (id === 0) t = realtimeNs();
      else if (id === 1) t = sys.monotonicNs();
      else t = sys.cpuNs();
      mem.setU64(out, t);
      return E.SUCCESS;
    },

    fd_advise() { return E.SUCCESS; },
    fd_allocate(fd, offset, len) {
      const d = fileDesc(fd);
      if (d === null) return E.BADF;
      return guard(() => {
        const want = offset + len;
        if (sys.fs.fstatSync(d.nfd, { bigint: true }).size < want) sys.fs.ftruncateSync(d.nfd, Number(want));
        return E.SUCCESS;
      });
    },
    fd_close(fd) { return -k.close(n(fd)); },
    fd_datasync(fd) { const d = fileDesc(fd); return d ? guard(() => (sys.fs.fdatasyncSync(d.nfd), 0)) : E.BADF; },
    fd_sync(fd) { const d = fileDesc(fd); return d ? guard(() => (sys.fs.fsyncSync(d.nfd), 0)) : E.BADF; },
    fd_fdstat_get(fd, out) {
      const d = desc(fd);
      if (!d) return E.BADF;
      let base = RIGHTS_ALL;
      if (!d.canRead) base &= ~(R_READ | R_READDIR);
      if (!d.canWrite) base &= ~R_WRITE;
      const p = n(out);
      mem.setU8(p, d.filetype);
      mem.setU16(p + 2, (d.append ? FDF.APPEND : 0) | (d.nonblock ? FDF.NONBLOCK : 0));
      mem.setU64(p + 8, base);
      mem.setU64(p + 16, RIGHTS_ALL);
      return E.SUCCESS;
    },
    fd_fdstat_set_flags(fd, flags) {
      const d = desc(fd);
      if (!d) return E.BADF;
      d.nonblock = (flags & FDF.NONBLOCK) !== 0;
      d.append = (flags & FDF.APPEND) !== 0;
      k.notify();
      return E.SUCCESS;
    },
    fd_fdstat_set_rights() { return E.SUCCESS; },
    fd_filestat_get(fd, out) {
      const d = desc(fd);
      if (!d) return E.BADF;
      if (typeof d.stat !== 'function') { writeFilestat(out, null, d.filetype); return E.SUCCESS; }
      return guard(() => { writeFilestat(out, d.stat(), d.filetype); return E.SUCCESS; });
    },
    fd_filestat_set_size(fd, size) {
      const d = fileDesc(fd);
      if (d === null) return E.BADF;
      const len = offset(size, E.FBIG);
      if (len < 0) return -len;
      return guard(() => (sys.fs.ftruncateSync(d.nfd, len), 0));
    },
    fd_filestat_set_times(fd, atim, mtim, flags) {
      const d = fileDesc(fd);
      if (d === null) return E.BADF;
      return guard(() => {
        const st = (flags & 5) !== 5 ? sys.fs.fstatSync(d.nfd, { bigint: true }) : null;
        sys.fs.futimesSync(d.nfd, ...times(atim, mtim, flags, st));
        return E.SUCCESS;
      });
    },
    fd_pread(fd, iovs, count, at, out) {
      const d = fileDesc(fd);
      if (d === null) return desc(fd) ? E.SPIPE : E.BADF;
      const base = offset(at, E.OVERFLOW);
      if (base < 0) return -base;
      return finish(transfer(iovs, count, (u8, done) => (base + done + u8.length > Number.MAX_SAFE_INTEGER ? -E.OVERFLOW : d.pread(u8, base + done))), out);
    },
    fd_pwrite(fd, iovs, count, at, out) {
      const d = fileDesc(fd);
      if (d === null) return desc(fd) ? E.SPIPE : E.BADF;
      const base = offset(at, E.FBIG);
      if (base < 0) return -base;
      return finish(transfer(iovs, count, (u8, done) => (base + done + u8.length > Number.MAX_SAFE_INTEGER ? -E.FBIG : d.pwrite(u8, base + done))), out);
    },
    fd_prestat_get(fd, out) {
      const name = k.prestat[n(fd)];
      if (name === undefined) {
        // wasi-libc stops at BADF and skips tags other than directory.
        if (n(fd) < 3 || n(fd) >= preopenStart) return E.BADF;
        mem.setU8(out, 0xff);
        mem.setSize(n(out) + mem.S, 0);
        return E.SUCCESS;
      }
      mem.setU8(out, 0);
      mem.setSize(n(out) + mem.S, enc.encode(name).length);
      return E.SUCCESS;
    },
    fd_prestat_dir_name(fd, p, len) {
      const name = k.prestat[n(fd)];
      if (name === undefined) return E.BADF;
      mem.u8.set(enc.encode(name).subarray(0, n(len)), n(p));
      return E.SUCCESS;
    },
    fd_read(fd, iovs, count, out) {
      const d = desc(fd);
      if (!d) return E.BADF;
      if (d instanceof FileDesc) return finish(transfer(iovs, count, (u8) => d.read(u8)), out);
      const r = readOnce(d, iovs, count);
      if (r === -E.AGAIN && blocks(d)) return MUST_WAIT;
      return finish(r, out);
    },
    fd_readdir(fd, buf, len, cookie, out) {
      const d = fileDesc(fd);
      if (d === null) return E.BADF;
      if (d.filetype !== FT.DIR) return E.NOTDIR;
      return guard(() => {
        if (d.stat().nlink === 0n) {
          mem.setSize(out, 0);
          return E.SUCCESS;
        }
        const base = checkBase(sys.fs, d);
        if (base < 0) return -base;
        if (cookie === 0n || d.entries === null) {
          const names = sys.fs.readdirSync(d.path, { encoding: 'buffer' });
          d.entries = ['.', '..', ...names.map(byteString)];
        }
        let p = n(buf);
        const end = p + n(len);
        for (let i = Number(cookie); i < d.entries.length && p < end; i++) {
          const name = d.entries[i];
          const bytes = stringBytes(name);
          let ino = 0n;
          let type = FT.UNKNOWN;
          try {
            const st = sys.fs.lstatSync(`${d.path === '/' ? '' : d.path}/${name}`, { bigint: true });
            ino = st.ino;
            type = filetypeOf(st);
          } catch {}
          const head = new Uint8Array(24);
          const hv = new DataView(head.buffer);
          hv.setBigUint64(0, BigInt(i + 1), true);
          hv.setBigUint64(8, ino, true);
          hv.setUint32(16, bytes.length, true);
          hv.setUint8(20, type);
          const rec = new Uint8Array(24 + bytes.length);
          rec.set(head);
          rec.set(bytes, 24);
          const take = Math.min(rec.length, end - p);
          mem.u8.set(rec.subarray(0, take), p);
          p += take;
        }
        mem.setSize(out, p - n(buf));
        return E.SUCCESS;
      });
    },
    fd_renumber(from, to) { return -k.renumber(n(from), n(to)); },
    fd_seek(fd, offset, whence, out) {
      const d = desc(fd);
      if (!d) return E.BADF;
      if (typeof d.seek !== 'function') return E.SPIPE;
      const r = d.seek(offset, whence);
      if (r < 0) return -r;
      mem.setU64(out, BigInt(d.pos));
      return E.SUCCESS;
    },
    fd_tell(fd, out) {
      const d = desc(fd);
      if (!d) return E.BADF;
      if (typeof d.seek !== 'function' || d.pos === null) return E.SPIPE;
      mem.setU64(out, BigInt(d.pos));
      return E.SUCCESS;
    },
    // Never waits, so that it need not suspend: a write in blocking mode
    // is taken whole (see Desc.write).
    fd_write(fd, iovs, count, out) {
      const d = desc(fd);
      if (!d) return E.BADF;
      if (d instanceof FileDesc) return finish(transfer(iovs, count, (u8) => d.write(u8)), out);
      return finish(brokenPipe(writev(d, iovs, count, !d.nonblock)), out);
    },

    path_create_directory(fd, p, len) {
      return onPath(fd, p, len, false, (path) => (sys.fs.mkdirSync(path), 0));
    },
    path_filestat_get(fd, flags, p, len, out) {
      const d = fileDesc(fd);
      const detached = guard(() => {
        if (!detachedDot(d, mem.path(p, len))) return false;
        writeFilestat(out, d.stat());
        return E.SUCCESS;
      });
      if (detached !== false) return detached;
      return onPath(fd, p, len, (flags & 1) !== 0, (path) => {
        const st = (flags & 1) ? sys.fs.statSync(path, { bigint: true }) : sys.fs.lstatSync(path, { bigint: true });
        writeFilestat(out, st);
        return E.SUCCESS;
      });
    },
    path_filestat_set_times(fd, flags, p, len, atim, mtim, fst) {
      const follow = (flags & 1) !== 0;
      return onPath(fd, p, len, follow, (path) => {
        const st = (fst & 5) !== 5 ? (follow ? sys.fs.statSync : sys.fs.lstatSync)(path, { bigint: true }) : null;
        (follow ? sys.fs.utimesSync : sys.fs.lutimesSync)(path, ...times(atim, mtim, fst, st));
        return E.SUCCESS;
      });
    },
    path_link(ofd, oflags, op, olen, nfd, np, nlen) {
      const to = pathOf(nfd, np, nlen, false);
      if (typeof to === 'number') return -to;
      return onPath(ofd, op, olen, (oflags & 1) !== 0, (from) => (sys.fs.linkSync(from, to), 0));
    },
    path_open(fd, dirflags, p, len, oflags, base, inheriting, fdflags, out) {
      const d = desc(fd);
      if (!d) return E.BADF;
      const write = (base & R_WRITE) !== 0n;
      const f = openAt(sys, d, mem.path(p, len), {
        read: (base & (R_READ | R_READDIR)) !== 0n || !write, write,
        creat: (oflags & O.CREAT) !== 0, excl: (oflags & O.EXCL) !== 0,
        trunc: (oflags & O.TRUNC) !== 0, directory: (oflags & O.DIRECTORY) !== 0,
        append: (fdflags & FDF.APPEND) !== 0, nonblock: (fdflags & FDF.NONBLOCK) !== 0,
        sync: (fdflags & (FDF.SYNC | FDF.RSYNC)) !== 0, dsync: (fdflags & FDF.DSYNC) !== 0,
        follow: (dirflags & 1) !== 0,
      }, 0o666);
      if (typeof f === 'number') return -f;
      mem.setU32(out, k.alloc(f));
      return E.SUCCESS;
    },
    path_readlink(fd, p, len, buf, buflen, out) {
      return onPath(fd, p, len, false, (path) => {
        const target = sys.fs.readlinkSync(path, { encoding: 'buffer' });
        const m = Math.min(target.length, n(buflen));
        mem.u8.set(target.subarray(0, m), n(buf));
        mem.setSize(out, m);
        return E.SUCCESS;
      });
    },
    path_remove_directory(fd, p, len) {
      return onPath(fd, p, len, false, (path) => (sys.fs.rmdirSync(path), 0));
    },
    path_rename(fd, op, olen, nfd, np, nlen) {
      const to = pathOf(nfd, np, nlen, false);
      if (typeof to === 'number') return -to;
      return onPath(fd, op, olen, false, (from) => (sys.fs.renameSync(from, to), 0));
    },
    path_symlink(op, olen, fd, np, nlen) {
      return onPath(fd, np, nlen, false, (to) => (sys.fs.symlinkSync(mem.path(op, olen), to), 0));
    },
    path_unlink_file(fd, p, len) {
      return onPath(fd, p, len, false, (path) => (sys.fs.unlinkSync(path), 0));
    },

    poll_oneoff(inp, outp, count, neventsp) {
      const p = pollRequest(inp, outp, count, neventsp);
      if (typeof p === 'number') return p;
      const ready = p.check();
      return ready.length > 0 ? p.emit(ready) : MUST_WAIT;
    },

    proc_exit(code) { throw new ExitStatus(code); },
    proc_raise() { return E.NOSYS; },
    random_get(buf, len) {
      const out = mem.bytes(buf, len);
      if (sys.randomFill) sys.randomFill(out);
      else for (let off = 0; off < out.length; off += 65536) crypto.getRandomValues(out.subarray(off, off + 65536));
      return E.SUCCESS;
    },
    sched_yield() { return E.SUCCESS; },

    sock_accept(fd, flags, out) {
      const d = desc(fd);
      if (!d) return E.BADF;
      if (typeof d.accept !== 'function') return E.NOTSOCK;
      const r = d.accept();
      if (typeof r === 'number') return -r;
      r.nonblock = (flags & FDF.NONBLOCK) !== 0;
      mem.setU32(out, k.alloc(r));
      return E.SUCCESS;
    },
    sock_recv(fd, iovs, count, riflags, outlen, outflags) {
      const d = desc(fd);
      if (!d) return E.BADF;
      const r = readOnce(d, iovs, count);
      if (r === -E.AGAIN && blocks(d)) return MUST_WAIT;
      if (r >= 0) mem.setU16(outflags, 0);
      return finish(r, outlen);
    },
    sock_send(fd, iovs, count, siflags, outlen) {
      const d = desc(fd);
      if (!d) return E.BADF;
      return finish(brokenPipe(writev(d, iovs, count)), outlen);
    },
    sock_shutdown(fd, how) {
      const d = desc(fd);
      if (!d) return E.BADF;
      if (typeof d.shutdown !== 'function') return E.NOTSOCK;
      return -d.shutdown(how);
    },
  };

  // An event's error is what the C library reports as POLLERR: any errno
  // but BADF (POLLNVAL) and PIPE (POLLHUP). A failed connect is one, so its
  // caller reads SO_ERROR instead of taking writability for success.
  const pollError = (d) => {
    const e = d.soError || d.err || E.IO;
    return e === E.BADF || e === E.PIPE ? E.IO : e;
  };

  // poll_oneoff's subscriptions: check() lists the ready ones, emit()
  // writes them out; deadline() is the earliest clock's (null if none).
  function pollRequest(inp, outp, count, neventsp) {
    const subs = [];
    for (let i = 0; i < n(count); i++) {
      const p = n(inp) + i * 48;
      const tag = mem.u8at(p + 8);
      const s = { userdata: mem.u64(p), tag };
      if (tag === 0) {
        const id = mem.u32(p + 16), timeout = mem.u64(p + 24), flags = mem.u16(p + 40);
        const now = id === 0 ? realtimeNs() : sys.monotonicNs();
        const rel = (flags & 1) ? timeout - now : timeout;
        s.deadline = sys.monotonicNs() + (rel > 0n ? rel : 0n);
      } else {
        s.fd = mem.u32(p + 16);
      }
      subs.push(s);
    }
    if (subs.length === 0) return E.INVAL;
    const check = () => {
      const ready = [];
      const now = sys.monotonicNs();
      for (const s of subs) {
        if (s.tag === 0) {
          if (now >= s.deadline) ready.push([s, 0, 0]);
          continue;
        }
        const d = k.get(s.fd);
        if (!d) { ready.push([s, E.BADF, 0]); continue; }
        const want = s.tag === 1 ? POLL.IN : POLL.OUT;
        const bits = d.poll(want);
        if (bits & (want | POLL.ERR | POLL.HUP)) ready.push([s, (bits & POLL.ERR) ? pollError(d) : 0, (bits & POLL.HUP) ? 1 : 0]);
      }
      return ready;
    };
    const emit = (ready) => {
      ready.forEach(([s, err, hup], i) => {
        const p = n(outp) + i * 32;
        mem.setU64(p, s.userdata);
        mem.setU16(p + 8, err);
        mem.setU8(p + 10, s.tag);
        mem.setU64(p + 16, 0n);
        mem.setU16(p + 24, hup);
      });
      mem.setSize(neventsp, ready.length);
      return E.SUCCESS;
    };
    const clocks = subs.filter((s) => s.tag === 0).map((s) => s.deadline);
    const deadline = clocks.length > 0 ? clocks.reduce((x, y) => (x < y ? x : y)) : null;
    const reads = subs.filter((s) => s.tag === 1).map((s) => s.fd);
    return { check, emit, deadline, reads, clocksOnly: clocks.length === subs.length };
  }

  const msUntil = (deadline) => Math.max(0, Math.ceil(Number(deadline - sys.monotonicNs()) / 1e6));

  // The calls that wait (suspending): they start over and wait for a change
  // between attempts, and end with EINTR when an interrupt is delivered.
  // A wait the caller could not suspend for (JSPI threw SuspendError in
  // the trampoline, which then calls abandon()) is dropped: it must not
  // take input or write results into memory afterwards. `started` is the
  // wait last begun, which is the one a SuspendError is about.
  let started = null;
  const begin = () => (started = { abandoned: false });
  const abandon = () => {
    if (started !== null) { started.abandoned = true; started = null; k.notify(); }
  };
  const interrupted = () => {
    if (!k.interruptPending) return false;
    k.deliverInterrupt();
    return true;
  };
  const readWait = (fd, iovs, count, done) => {
    if (interrupted()) return E.INTR;
    const seen = k.interrupts;
    const w = begin();
    return k.readingWhile([n(fd)], (async () => {
      for (;;) {
        if (w.abandoned) return E.INTR;
        const d = desc(fd);
        if (!d) return E.BADF;
        const r = readOnce(d, iovs, count);
        if (r !== -E.AGAIN || !blocks(d)) return done(r);
        if (k.interrupts !== seen) return E.INTR;
        await k.changed();
      }
    })());
  };
  const waiting = {
    fd_read: (fd, iovs, count, out) => readWait(fd, iovs, count, (r) => finish(r, out)),
    sock_recv: (fd, iovs, count, riflags, outlen, outflags) => readWait(fd, iovs, count, (r) => {
      if (r >= 0) mem.setU16(outflags, 0);
      return finish(r, outlen);
    }),
    poll_oneoff: (inp, outp, count, neventsp) => {
      const p = pollRequest(inp, outp, count, neventsp);
      if (typeof p === 'number') return p;
      if (interrupted()) return E.INTR;
      const seen = k.interrupts;
      const w = begin();
      return k.readingWhile(p.reads, (async () => {
        for (;;) {
          if (w.abandoned) return E.INTR;
          const r = p.check();
          if (r.length > 0) return p.emit(r);
          if (k.interrupts !== seen) return E.INTR;
          await k.untilDeadline(p.deadline, sys);
        }
      })());
    },
  };
  // Where the caller cannot be suspended: a wait for clocks alone sleeps;
  // any other fails (MUST_WAIT: the trampoline throws the SuspendError).
  const synchronous = {
    fd_read() { abandon(); return MUST_WAIT; },
    sock_recv() { abandon(); return MUST_WAIT; },
    poll_oneoff(inp, outp, count, neventsp) {
      abandon();
      const p = pollRequest(inp, outp, count, neventsp);
      if (typeof p === 'number') return p;
      let r = p.check();
      if (r.length > 0) return p.emit(r);
      if (!p.clocksOnly) return MUST_WAIT;
      if (sys.advanceClock) {
        sys.advanceClock(p.deadline);
        return p.emit(p.check());
      }
      if (typeof sys.sleepSync !== 'function') return MUST_WAIT;
      sys.sleepSync(msUntil(p.deadline));
      while ((r = p.check()).length === 0) sys.sleepSync(1);
      return p.emit(r);
    },
  };

  const zero = mem.is64 ? 0n : 0;
  const sp_get = () => stackPointer()?.value ?? zero;
  const sp_set = (v) => { const g = stackPointer(); if (g) g.value = v; };

  // Imports for `module`; those that may wait go through a trampoline.
  return (module) => {
    const imports = {};
    for (const { module: mod, name: imp, kind } of WebAssembly.Module.imports(module)) {
      if (mod !== 'wasi_snapshot_preview1' || kind !== 'function') continue;
      const base = mem.is64 ? imp.replace(/_wasm64$/, '') : imp;
      const f = calls[base];
      if (!f) { imports[imp] = () => E.NOSYS; continue; }
      if (!(base in WAITING)) { imports[imp] = f; continue; }
      const t = { now: f, wait: k.suspending(waiting[base]), sync: synchronous[base], sp_get, sp_set };
      const sp = mem.is64 ? 0x7e : 0x7f;
      imports[imp] = new WebAssembly.Instance(trampoline(WAITING[base][mem.is64 ? 1 : 0], true, sp), { t }).exports.f;
    }
    return imports;
  };
}
