// This file is a part of Julia. License is MIT: https://julialang.org/license

// WASI preview1 at both widths over the descriptor table of kernel.mjs. File
// system calls go to `sys.fs`, which has the shape of Node's synchronous `fs`
// API (a browser host supplies its own). The memory64 libc appends `_wasm64`
// to every import name; arguments that are 64-bit in both widths
// (timestamps, offsets, rights) are BigInt in both.
//
// fd_read, sock_recv and poll_oneoff are suspending imports (JSPI): they wait
// for a blocking read of a pipe, socket or terminal with no data, or a sleep,
// and under JSPI every call of a suspending import needs a suspendable entry.
// fd_write never waits (a write in blocking mode is taken whole), so it is a
// plain import.

import { E, FT, POLL, Desc, ExitStatus, errnoOf, unsigned } from './kernel.mjs';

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
  constructor(sys, nfd, path, filetype) {
    super(1 /* KIND.FILE */, filetype);
    this.sys = sys;
    this.nfd = nfd;
    this.path = path;
    this.pos = 0;
    this.entries = null;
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
        const n = this.sys.fs.writeSync(this.nfd, u8, 0, u8.length, null);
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

export function wasi({ mem, kernel, sys, args, env }) {
  const k = kernel;
  const n = unsigned;
  const enc = new TextEncoder();
  const argv = args.map((a) => enc.encode(`${a}\0`));
  const envv = Object.entries(env).map(([key, v]) => enc.encode(`${key}=${v}\0`));

  const strings = (list) => ({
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
  });
  const a = strings(argv), e = strings(envv);

  const desc = (fd) => k.get(n(fd));
  const fileDesc = (fd) => { const d = desc(fd); return d instanceof FileDesc ? d : null; };
  const pathOf = (fd, p, len) => {
    const d = fileDesc(fd);
    if (d === null || d.filetype !== FT.DIR) return null;
    const rel = mem.str(p, len);
    if (rel.startsWith('/')) return null;
    if (rel === '' || rel === '.') return d.path;
    return d.path.endsWith('/') ? d.path + rel : `${d.path}/${rel}`;
  };
  const guard = (f) => { try { return f(); } catch (err) { return errnoOf(err); } };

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
    const sec = (ns) => Number(ns) / 1e9;
    const at = flags & 2 ? now : flags & 1 ? atim : current?.atimeNs;
    const mt = flags & 8 ? now : flags & 4 ? mtim : current?.mtimeNs;
    return [sec(at), sec(mt)];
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

  // A blocking read waits for data; a non-blocking one fails with EAGAIN.
  const readv = (d, iovs, count) => {
    const attempt = () => {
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
    if (d.nonblock || d instanceof FileDesc) return attempt();
    return k.retry(attempt);
  };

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
      if (id === 0) t = BigInt(Date.now()) * 1000000n;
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
      const d = fileDesc(fd);
      if (d === null || !d.preopen) return E.BADF;
      mem.setU8(out, 0);
      mem.setSize(n(out) + mem.S, enc.encode(d.preopen).length);
      return E.SUCCESS;
    },
    fd_prestat_dir_name(fd, p, len) {
      const d = fileDesc(fd);
      if (d === null || !d.preopen) return E.BADF;
      mem.u8.set(enc.encode(d.preopen).subarray(0, n(len)), n(p));
      return E.SUCCESS;
    },
    fd_read(fd, iovs, count, out) {
      const d = desc(fd);
      if (!d) return E.BADF;
      if (d instanceof FileDesc) return finish(transfer(iovs, count, (u8) => d.read(u8)), out);
      const r = readv(d, iovs, count);
      if (typeof r === 'number') return finish(r, out);
      return r.then((v) => finish(v, out));
    },
    fd_readdir(fd, buf, len, cookie, out) {
      const d = fileDesc(fd);
      if (d === null) return E.BADF;
      if (d.filetype !== FT.DIR) return E.NOTDIR;
      return guard(() => {
        if (cookie === 0n || d.entries === null) {
          const list = sys.fs.readdirSync(d.path, { withFileTypes: true });
          d.entries = [['.', FT.DIR], ['..', FT.DIR]].concat(list.map((ent) => [ent.name, filetypeOf(ent)]));
        }
        let p = n(buf);
        const end = p + n(len);
        for (let i = Number(cookie); i < d.entries.length && p < end; i++) {
          const [name, type] = d.entries[i];
          const bytes = enc.encode(name);
          let ino = 0n;
          try { ino = sys.fs.lstatSync(`${d.path}/${name}`, { bigint: true }).ino; } catch {}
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
      return finish(writev(d, iovs, count, !d.nonblock), out);
    },

    path_create_directory(fd, p, len) {
      const path = pathOf(fd, p, len);
      if (path === null) return E.NOTCAPABLE;
      return guard(() => (sys.fs.mkdirSync(path), 0));
    },
    path_filestat_get(fd, flags, p, len, out) {
      const path = pathOf(fd, p, len);
      if (path === null) return E.NOTCAPABLE;
      return guard(() => {
        const st = (flags & 1) ? sys.fs.statSync(path, { bigint: true }) : sys.fs.lstatSync(path, { bigint: true });
        writeFilestat(out, st);
        return E.SUCCESS;
      });
    },
    path_filestat_set_times(fd, flags, p, len, atim, mtim, fst) {
      const path = pathOf(fd, p, len);
      if (path === null) return E.NOTCAPABLE;
      return guard(() => {
        const follow = (flags & 1) !== 0;
        const st = (fst & 5) !== 5 ? (follow ? sys.fs.statSync : sys.fs.lstatSync)(path, { bigint: true }) : null;
        (follow ? sys.fs.utimesSync : sys.fs.lutimesSync)(path, ...times(atim, mtim, fst, st));
        return E.SUCCESS;
      });
    },
    path_link(ofd, oflags, op, olen, nfd, np, nlen) {
      const from = pathOf(ofd, op, olen), to = pathOf(nfd, np, nlen);
      if (from === null || to === null) return E.NOTCAPABLE;
      return guard(() => (sys.fs.linkSync(from, to), 0));
    },
    path_open(fd, dirflags, p, len, oflags, base, inheriting, fdflags, out) {
      const path = pathOf(fd, p, len);
      if (path === null) return E.NOTCAPABLE;
      const C = sys.fs.constants;
      const wantRead = (base & (R_READ | R_READDIR)) !== 0n;
      const wantWrite = (base & R_WRITE) !== 0n;
      let flags = wantWrite ? (wantRead ? C.O_RDWR : C.O_WRONLY) : C.O_RDONLY;
      if (oflags & O.CREAT) flags |= C.O_CREAT;
      if (oflags & O.EXCL) flags |= C.O_EXCL;
      if (oflags & O.TRUNC) flags |= C.O_TRUNC;
      if (oflags & O.DIRECTORY) flags |= C.O_DIRECTORY;
      if (fdflags & FDF.APPEND) flags |= C.O_APPEND;
      if (fdflags & (FDF.SYNC | FDF.RSYNC)) flags |= C.O_SYNC;
      if (fdflags & FDF.DSYNC) flags |= C.O_DSYNC;
      if (!(dirflags & 1)) flags |= C.O_NOFOLLOW;
      return guard(() => {
        const nfd = sys.fs.openSync(path, flags, 0o666);
        let st;
        try { st = sys.fs.fstatSync(nfd); } catch (err) { sys.fs.closeSync(nfd); throw err; }
        const d = new FileDesc(sys, nfd, path, filetypeOf(st));
        d.canRead = wantRead || !wantWrite;
        d.canWrite = wantWrite;
        d.append = (fdflags & FDF.APPEND) !== 0;
        d.nonblock = (fdflags & FDF.NONBLOCK) !== 0;
        mem.setU32(out, k.alloc(d));
        return E.SUCCESS;
      });
    },
    path_readlink(fd, p, len, buf, buflen, out) {
      const path = pathOf(fd, p, len);
      if (path === null) return E.NOTCAPABLE;
      return guard(() => {
        const target = sys.fs.readlinkSync(path, { encoding: 'buffer' });
        const m = Math.min(target.length, n(buflen));
        mem.u8.set(target.subarray(0, m), n(buf));
        mem.setSize(out, m);
        return E.SUCCESS;
      });
    },
    path_remove_directory(fd, p, len) {
      const path = pathOf(fd, p, len);
      if (path === null) return E.NOTCAPABLE;
      return guard(() => (sys.fs.rmdirSync(path), 0));
    },
    path_rename(fd, op, olen, nfd, np, nlen) {
      const from = pathOf(fd, op, olen), to = pathOf(nfd, np, nlen);
      if (from === null || to === null) return E.NOTCAPABLE;
      return guard(() => (sys.fs.renameSync(from, to), 0));
    },
    path_symlink(op, olen, fd, np, nlen) {
      const to = pathOf(fd, np, nlen);
      if (to === null) return E.NOTCAPABLE;
      return guard(() => (sys.fs.symlinkSync(mem.str(op, olen), to), 0));
    },
    path_unlink_file(fd, p, len) {
      const path = pathOf(fd, p, len);
      if (path === null) return E.NOTCAPABLE;
      return guard(() => (sys.fs.unlinkSync(path), 0));
    },

    poll_oneoff(inp, outp, count, neventsp) {
      const subs = [];
      for (let i = 0; i < n(count); i++) {
        const p = n(inp) + i * 48;
        const tag = mem.u8at(p + 8);
        const s = { userdata: mem.u64(p), tag };
        if (tag === 0) {
          const id = mem.u32(p + 16), timeout = mem.u64(p + 24), flags = mem.u16(p + 40);
          const now = id === 0 ? BigInt(Date.now()) * 1000000n : sys.monotonicNs();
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
          const bits = d.poll();
          const want = s.tag === 1 ? POLL.IN : POLL.OUT;
          if (bits & (want | POLL.ERR | POLL.HUP)) ready.push([s, 0, (bits & POLL.HUP) ? 1 : 0]);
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
      const ready = check();
      if (ready.length > 0) return emit(ready);
      return (async () => {
        for (;;) {
          const deadlines = subs.filter((s) => s.tag === 0).map((s) => s.deadline);
          let ms = Infinity;
          if (deadlines.length > 0) {
            const first = deadlines.reduce((x, y) => (x < y ? x : y));
            ms = Math.max(0, Math.ceil(Number(first - sys.monotonicNs()) / 1e6));
          }
          await k.until(ms);
          const r = check();
          if (r.length > 0) return emit(r);
        }
      })();
    },

    proc_exit(code) { throw new ExitStatus(code); },
    proc_raise() { return E.NOSYS; },
    random_get(buf, len) {
      const out = mem.bytes(buf, len);
      for (let off = 0; off < out.length; off += 65536) crypto.getRandomValues(out.subarray(off, off + 65536));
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
      const r = readv(d, iovs, count);
      const done = (v) => { if (v >= 0) mem.setU16(outflags, 0); return finish(v, outlen); };
      return typeof r === 'number' ? done(r) : r.then(done);
    },
    sock_send(fd, iovs, count, siflags, outlen) {
      const d = desc(fd);
      if (!d) return E.BADF;
      return finish(writev(d, iovs, count), outlen);
    },
    sock_shutdown(fd, how) {
      const d = desc(fd);
      if (!d) return E.BADF;
      if (typeof d.shutdown !== 'function') return E.NOTSOCK;
      return -d.shutdown(how);
    },
  };

  // Imports for `module`, wrapping those that may wait in Suspending.
  const suspending = new Set(['fd_read', 'poll_oneoff', 'sock_recv']);
  return (module) => {
    const imports = {};
    for (const { module: mod, name, kind } of WebAssembly.Module.imports(module)) {
      if (mod !== 'wasi_snapshot_preview1' || kind !== 'function') continue;
      const base = mem.is64 ? name.replace(/_wasm64$/, '') : name;
      const f = calls[base];
      if (!f) { imports[name] = () => E.NOSYS; continue; }
      imports[name] = suspending.has(base) ? new WebAssembly.Suspending(f) : f;
    }
    return imports;
  };
}
