// This file is a part of Julia. License is MIT: https://julialang.org/license

// The libuv import module: wait, wake and io, as declared by libuv's
// src/unix/wasi-host.h. Records are little-endian with explicit widths;
// pointers and sizes inside records are the module's width.
//
// wait() is the one suspending import (JSPI): every call of it is a
// suspension point, so libuv calls it only to block, after io(EVENTS) found
// nothing, or with deadline 0 to let the host run from a loop poll that may
// block. wake and io never suspend and may be called from an export that was
// not made suspendable. The host never suspends the module on its own.
//
// Loop events (token 0) belong to the loop poll that is blocked, if one is:
// while it is, a wait or EVENTS of token 0 from another execution takes
// none, so that the blocked poll still sees them. A yield that is not a
// loop poll (the module's scheduler) passes a token that names no
// operation, and takes nothing.
//
// Processes: with `processes` false SPAWN fails with EPERM, and KILL does
// for any process the module did not start. A child gets the module's
// environment unless SPAWN gives one, and the module's working directory
// (`cwd`, a name in its file name space) unless SPAWN gives one.
//
// Signals: KILL of the module's own process id is the kernel's raise(), so
// it never reaches the host's process; KILL of a process group or of every
// process (pid 0 or less) fails with EPERM. Other targets are the host's
// (sys.kill): its own children, the instances it descends from, and with
// `processes` any other process. SIGNAL sets a signal's disposition: bit 0
// caught (delivered as a WAKE event whose value is the signal), bit 1
// ignored, bit 2 defers the fatal default to the module. Mode 8 ends the
// module by signal without consulting those dispositions. The host listens
// while any disposition bit is set (except for SIGPIPE), and for SIGUSR1
// because Node has its own action for it.

import { E, POLL, KIND, SIG, PipeEnd, Terminated, unsigned, errnoOf, stringBytes, environmentBytes } from './kernel.mjs';
import { resolveAt, resolvePathAt, resolveGuest, guestPreopen, openAt, cwdGuestPath, pathInMount, detachedDot } from './wasi.mjs';
import { HTTP_IO, httpHost } from './http.mjs';

const OP = {
  FD_LEASE: 43,
  SOCKET: 1, BIND: 2, LISTEN: 3, CONNECT: 4, GETSOCKNAME: 5, GETPEERNAME: 6,
  SETSOCKOPT: 7, GETSOCKOPT: 8, SENDTO: 9, RECVFROM: 10, PIPE: 11, SPAWN: 12,
  KILL: 13, GETADDRINFO: 14, GETNAMEINFO: 15, TAKE: 16, CANCEL: 17, POLL: 18,
  FDINFO: 19, TTY_MODE: 20, TTY_SIZE: 21, SIGNAL: 22, FS_WATCH: 23,
  FS_UNWATCH: 24, SYSINFO: 25, DUP: 26, SHUTDOWN: 27, NREAD: 28, FORGET: 29,
  EVENTS: 30, STAT: 31, CHMOD: 32, CHOWN: 33, ACCESS: 34, STATFS: 35, OPEN: 36,
  MKDIR: 37, DUP2: 38, IFADDRS: 39, MCAST: 40, HOME: 42, CHDIR: 45, CWD: 46,
};
const PATH_FOLLOW = 1, PATH_EMPTY = 2;
const OPEN = { READ: 1, WRITE: 2, CREAT: 4, EXCL: 8, TRUNC: 16, DIRECTORY: 32, APPEND: 64, NONBLOCK: 128, SYNC: 256, DSYNC: 512 };
const IFADDR_SIZE = 320;
// st_mode of descriptors that are not files at the host.
const S_IFIFO = 0o010000, S_IFSOCK = 0o140000;
const EV = { WAKE: 0, READY: 1, DONE: 2, EXIT: 3, FS: 4 };
const DONE = 0, PENDING = 1;
const IO_SYNC = 0x80000000;
const SIGNAL_MODE = { WATCHED: 1, IGNORED: 2, DEFER_DEFAULT: 4, TERMINATE: 8 };
const FOREVER = 0xffffffffffffffffn;
const EVENT_SIZE = 24;
const ADDR_SIZE = 144;
const AF = { 0: null, 1: 'inet', 2: 'inet6', 3: 'local' };
const AF_WIRE = { inet: 1, inet6: 2, local: 3 };
const NO_ID = 0xffffffff;
const SYNTHETIC_ID = 65534;

// Swapping the two IDs preserves the stat-to-chown round trip for every owner.
function swapOwnerId(id, host) {
  if (id === host) return SYNTHETIC_ID;
  if (id === SYNTHETIC_ID) return host;
  return id;
}

function ipv4Bytes(s) { return s.split('.').map(Number); }

function ipv6Bytes(s) {
  s = s.split('%')[0];
  let tail = [];
  const v4 = s.match(/(\d+\.\d+\.\d+\.\d+)$/);
  if (v4) {
    const b = ipv4Bytes(v4[1]);
    tail = [(b[0] << 8) | b[1], (b[2] << 8) | b[3]];
    s = s.slice(0, -v4[1].length);
    if (s.endsWith(':') && !s.endsWith('::')) s = s.slice(0, -1);
  }
  const [head, rest] = s.includes('::') ? s.split('::') : [s, null];
  const parse = (x) => (x === '' ? [] : x.split(':').map((h) => parseInt(h, 16)));
  const h = parse(head);
  const r = rest === null ? [] : parse(rest);
  const fill = 8 - h.length - r.length - tail.length;
  const words = h.concat(new Array(rest === null ? 0 : fill).fill(0), r, tail);
  const out = new Uint8Array(16);
  words.forEach((w, i) => { out[2 * i] = w >> 8; out[2 * i + 1] = w & 255; });
  return out;
}

function ipv6String(b) {
  const w = [];
  for (let i = 0; i < 16; i += 2) w.push((b[i] << 8) | b[i + 1]);
  if (w.slice(0, 5).every((x) => x === 0) && w[5] === 0xffff) return `::ffff:${b[12]}.${b[13]}.${b[14]}.${b[15]}`;
  let best = -1, len = 0;
  for (let i = 0; i < 8;) {
    if (w[i] !== 0) { i++; continue; }
    let j = i;
    while (j < 8 && w[j] === 0) j++;
    if (j - i > len && j - i > 1) { best = i; len = j - i; }
    i = j;
  }
  const hex = (a) => a.map((x) => x.toString(16)).join(':');
  if (best < 0) return hex(w);
  return `${hex(w.slice(0, best))}::${hex(w.slice(best + len))}`;
}

export function uvHost({ mem, kernel, sys, is64, processes = true, env = {} }) {
  const k = kernel;
  const http = sys.fetch && httpHost(kernel, mem, sys.fetch);
  const S = mem.S;
  const { uid: hostUid, gid: hostGid } = sys.identity();
  const byteEnv = environmentBytes(env);
  const home = stringBytes(byteEnv.find((v) => v.startsWith('HOME='))?.slice(5) ?? '/');
  const cwd = byteEnv.find((v) => v.startsWith('PWD='))?.slice(4) ?? '/';
  let cwdFd = -1;
  const queue = [];                // events for loop polls, not yet returned
  const watches = new Map();       // fd -> UV__WASI_POLL_* bits
  const leases = new Map();
  let nextLease = 0n;
  const results = new Map();       // token -> [Uint8Array] for TAKE
  const ops = new Map();           // token -> the pending operation
  const watchers = new Map();      // token -> fs watcher
  const syncOps = new Set();       // tokens of pending synchronous operations
  const syncDone = new Map();      // token -> terminal event of one of them
  let woken = false;
  let polling = false;             // a loop poll is blocked
  k.onClose = (fd) => watches.delete(fd);
  // pids of children that exited and whose EXIT event the module has not
  // taken: a signal to one is accepted and delivers nothing, as to a zombie.
  const unreaped = new Set();
  let selfPid = null;
  const isSelf = (pid) => pid === (selfPid ??= sys.sysinfo(is64).pid);

  const emit = (token, kind, status, value, pid = 0) => {
    const ev = { token, kind, status, value: BigInt(value), pid };
    if (kind === EV.DONE && syncOps.delete(token)) syncDone.set(token, ev);
    else queue.push(ev);
    k.notify();
  };
  k.onCaught = (signum) => emit(0n, EV.WAKE, 0, signum);
  const receive = (signum) => k.receive(signum);
  sys.signal(SIG.USR1, true, receive);
  // Starts an operation that completes later; returns its finisher, which
  // does nothing once the operation was cancelled or forgotten.
  const begin = (token) => {
    const op = { token };
    ops.set(token, op);
    return (status, value = 0, result = null) => {
      if (ops.get(token) !== op) return;
      ops.delete(token);
      if (result !== null) results.set(token, [result]);
      emit(token, EV.DONE, status, value);
    };
  };

  const readAddr = (p) => {
    p = Number(p);
    const family = AF[mem.u16(p)] ?? null;
    const a = { family, port: mem.u16(p + 2), flowinfo: mem.u32(p + 4), scope_id: mem.u32(p + 8) };
    if (family === 'inet') a.address = Array.from(mem.bytes(p + 12, 4)).join('.');
    else if (family === 'inet6') a.address = ipv6String(mem.bytes(p + 12, 16));
    else if (family === 'local') a.path = mem.path(p + 32, Math.min(mem.u32(p + 28), 112));
    return a;
  };
  const addrBytes = (a) => {
    const out = new Uint8Array(ADDR_SIZE);
    const v = new DataView(out.buffer);
    if (!a || !a.family) return out;
    v.setUint16(0, AF_WIRE[a.family], true);
    if (a.family === 'local') {
      const path = stringBytes(a.path ?? '').subarray(0, 111);
      v.setUint32(28, path.length, true);
      out.set(path, 32);
      return out;
    }
    v.setUint16(2, a.port ?? 0, true);
    if (a.family === 'inet') out.set(ipv4Bytes(a.address), 12);
    else out.set(ipv6Bytes(a.address), 12);
    return out;
  };
  const writeAddr = (p, a) => mem.u8.set(addrBytes(a), Number(p));
  // A local address with its path mapped to the host's (a.host), or
  // -errno. Other addresses as they are.
  const hostAddr = (a, follow) => {
    if (a.family !== 'local' || !a.path) return a;
    if (a.path.startsWith('/')) {
      const host = resolveGuest(k, sys, a.path, follow);
      return typeof host === 'number' ? host : { ...a, host };
    }
    const at = fileAtCwd(a.path);
    if (at === null) return -E.NOENT;
    const target = resolvePathAt(sys, at.desc, at.rel, follow);
    if (typeof target === 'number') return target;
    const base = cwdFd < 0 ? '/' : cwdGuestPath(sys, at.desc);
    const path = typeof base === 'number' ? pathInMount(target.desc, target.path)
      : (base.endsWith('/') ? base : base + '/') + a.path;
    return path.length < 112 ? { ...a, path, host: target.path } : -E.NAMETOOLONG;
  };

  // The file a path record at req names: {desc} (UV__WASI_PATH_EMPTY) or
  // {path} on the host, or -errno. With `follow`, a link in the last
  // component is followed whatever the record says (for operations the
  // host can only do on a link's target).
  const pathRecord = (req) => mem.path(mem.size(req + 8), mem.size(req + 8 + S));
  const pathTarget = (req, follow = false, stat = false) => {
    const d = k.get(mem.i32(req));
    if (!d) return -E.BADF;
    const flags = mem.u32(req + 4);
    if (flags & PATH_EMPTY) return { desc: d };
    follow = follow || (flags & PATH_FOLLOW) !== 0;
    const rel = pathRecord(req);
    if (stat && detachedDot(d, rel)) return { desc: d };
    const path = resolveAt(sys, d, rel, follow);
    return typeof path === 'number' ? path : { path, follow };
  };
  const PATH_HDR = 8 + 2 * S;
  const guard = (f) => { try { return f(); } catch (e) { return -errnoOf(e); } };
  const fileAtCwd = (path) => {
    if (!path) return null;
    if (path.startsWith('/')) return guestPreopen(k, path);
    if (cwdFd >= 0) return { desc: k.get(cwdFd), rel: path };
    return guestPreopen(k, '/' + path);
  };
  const nativeFd = (d) => (typeof d.nfd === 'number' ? d.nfd : null);
  const writeStat = (res, st) => {
    const p = Number(res);
    const b = (x) => BigInt(x ?? 0);
    mem.setU64(p, b(st.dev));
    mem.setU64(p + 8, b(st.ino));
    mem.setU64(p + 16, b(st.nlink));
    mem.setU64(p + 24, b(st.size));
    mem.setU64(p + 32, b(st.rdev));
    mem.setU64(p + 40, b(st.blksize));
    mem.setU64(p + 48, b(st.blocks));
    mem.setU32(p + 56, Number(st.mode));
    mem.setU32(p + 60, swapOwnerId(Number(st.uid), hostUid));
    mem.setU32(p + 64, swapOwnerId(Number(st.gid), hostGid));
    mem.setU32(p + 68, 0);
    mem.setU64(p + 72, b(st.atimeNs));
    mem.setU64(p + 80, b(st.mtimeNs));
    mem.setU64(p + 88, b(st.ctimeNs));
  };
  // The status of a descriptor that is not a file at the host.
  const streamStat = (d) => {
    const now = BigInt(Date.now()) * 1000000n;
    return { dev: 0, ino: 0, nlink: 1, size: d.nread(), rdev: 0, blksize: 4096, blocks: 0,
      mode: d.kind === KIND.PIPE ? S_IFIFO | 0o600 : S_IFSOCK | 0o777, uid: hostUid, gid: hostGid,
      atimeNs: now, mtimeNs: now, ctimeNs: now };
  };

  const ready = () => {
    const out = [];
    for (const [fd, mask] of watches) {
      const d = k.get(fd);
      if (!d) continue;
      const bits = d.poll(mask) & (mask | POLL.ERR | POLL.HUP);
      if (bits) out.push({ token: BigInt(fd) + 1n, kind: EV.READY, status: 0, value: BigInt(bits) });
    }
    return out;
  };

  const store = (events, out) => {
    let p = unsigned(events);
    for (const ev of out) {
      mem.setU64(p, ev.token);
      mem.setU32(p + 8, ev.kind);
      mem.setI32(p + 12, ev.status);
      mem.setU64(p + 16, ev.value);
      p += EVENT_SIZE;
    }
    return out.length;
  };

  // At most `cap` events for a loop poll; what does not fit stays.
  const collect = (events, cap) => {
    const out = [];
    if (woken && out.length < cap) { woken = false; out.push({ token: 0n, kind: EV.WAKE, status: 0, value: 0n }); }
    while (out.length < cap && queue.length > 0) {
      const ev = queue.shift();
      if (ev.kind === EV.EXIT) unreaped.delete(ev.pid);
      out.push(ev);
    }
    for (const ev of ready()) if (out.length < cap) out.push(ev);
    return store(events, out);
  };

  // The terminal event of the synchronous operation `token`, if it came.
  const collectSync = (events, token) => {
    const ev = syncDone.get(token);
    if (ev === undefined) return 0;
    syncDone.delete(token);
    return store(events, [ev]);
  };

  // The events there are now: a loop poll's (token 0) or a synchronous
  // operation's. Loop events are not taken while a loop poll other than
  // the `owner` is blocked.
  const taker = (events, cap, token, owner = false) => {
    token = BigInt.asUintN(64, token);
    cap = unsigned(cap);
    if (cap < 1) return null;
    if (token !== 0n) return () => collectSync(events, token);
    return () => (polling && !owner ? 0 : collect(events, cap));
  };

  function wait(deadline, events, cap, token) {
    deadline = BigInt.asUintN(64, deadline);
    token = BigInt.asUintN(64, token);
    const take = taker(events, cap, token);
    if (take === null) return -E.INVAL;
    k.safePoint();
    if (deadline === 0n) { k.yields++; return yieldToHost().then(take); }
    const n = take();
    if (n > 0) return n;
    if (token === 0n) {
      if (polling) return -E.BUSY;
      polling = true;
    }
    const own = taker(events, cap, token, true);
    return (async () => {
      try {
        for (;;) {
          await k.untilDeadline(deadline === FOREVER ? null : deadline, sys);
          const m = own();
          if (m > 0 || (deadline !== FOREVER && sys.monotonicNs() >= deadline)) return m;
        }
      } finally {
        if (token === 0n) polling = false;
      }
    })();
  }

  // Lets the host's event loop run once.
  const immediates = new Set();
  const yieldToHost = () => new Promise((resolve) => {
    const h = sys.setImmediate(() => { immediates.delete(h); resolve(); });
    immediates.add(h);
  });

  function wake() {
    woken = true;
    k.notify();
  }

  const sock = (fd) => {
    const d = k.get(fd);
    if (!d) return -E.BADF;
    if (typeof d.connect !== 'function') return -E.NOTSOCK;
    return d;
  };

  const handlers = {
    [OP.SOCKET](req, res) {
      const family = AF[mem.u32(req)];
      if (!family) return -E.AFNOSUPPORT;
      const d = sys.socket(k, family, mem.u32(req + 4));
      if (typeof d === 'number') return d;
      mem.setI32(res, k.alloc(d));
      return DONE;
    },
    [OP.BIND](req, res, token) {
      const d = sock(mem.i32(req));
      if (typeof d === 'number') return d;
      const a = hostAddr(readAddr(req + 8), false);
      if (typeof a === 'number') return a;
      return d.bind(a, begin(token));
    },
    [OP.LISTEN](req) {
      const d = sock(mem.i32(req));
      if (typeof d === 'number') return d;
      if (typeof d.listen !== 'function') return -E.NOTSUP;
      return d.listen(mem.i32(req + 4));
    },
    [OP.CONNECT](req) {
      const d = sock(mem.i32(req));
      if (typeof d === 'number') return d;
      const a = hostAddr(readAddr(req + 8), true);
      if (typeof a === 'number') return a;
      return d.connect(a);
    },
    [OP.GETSOCKNAME](req, res) {
      const d = sock(mem.i32(req));
      if (typeof d === 'number') return d;
      writeAddr(res, d.sockname());
      return DONE;
    },
    [OP.GETPEERNAME](req, res) {
      const d = sock(mem.i32(req));
      if (typeof d === 'number') return d;
      const a = d.peername();
      if (typeof a === 'number') return a;
      writeAddr(res, a);
      return DONE;
    },
    [OP.SETSOCKOPT](req) {
      const d = sock(mem.i32(req));
      if (typeof d === 'number') return d;
      return d.setopt(mem.u32(req + 4), Number(mem.i64(req + 8)));
    },
    [OP.GETSOCKOPT](req, res) {
      const d = sock(mem.i32(req));
      if (typeof d === 'number') return d;
      mem.setU64(res, BigInt(d.getopt(mem.u32(req + 4))));
      return DONE;
    },
    [OP.SENDTO](req, res) {
      const d = k.get(mem.i32(req));
      if (!d) return -E.BADF;
      const iov = mem.iovecs(mem.size(req + 152), mem.size(req + 152 + S));
      const total = iov.reduce((s, [, len]) => s + len, 0);
      const data = new Uint8Array(total);
      let off = 0;
      for (const [p, len] of iov) { data.set(mem.bytes(p, len), off); off += len; }
      const addr = readAddr(req + 8);
      let r;
      if (typeof d.sendto === 'function') r = d.sendto(addr, data);
      else if (addr.family === null) r = d.write(data);
      else r = -E.ISCONN;
      if (r === -E.PIPE) k.raise(SIG.PIPE);
      if (r < 0) return r;
      mem.setU64(res, BigInt(r));
      return DONE;
    },
    [OP.RECVFROM](req, res) {
      const d = k.get(mem.i32(req));
      if (!d) return -E.BADF;
      const iov = mem.iovecs(mem.size(req + 8), mem.size(req + 8 + S));
      const total = iov.reduce((s, [, len]) => s + len, 0);
      const tmp = new Uint8Array(total);
      let r = typeof d.recvfrom === 'function' ? d.recvfrom(tmp) : d.read(tmp);
      if (typeof r === 'number') {
        if (r < 0) return r;
        r = { count: r, truncated: false, addr: null };
      }
      let off = 0;
      for (const [p, len] of iov) {
        if (off >= r.count) break;
        const m = Math.min(len, r.count - off);
        mem.u8.set(tmp.subarray(off, off + m), p);
        off += m;
      }
      const p = Number(res);
      mem.setU64(p, BigInt(r.count));
      mem.setU32(p + 8, r.truncated ? 1 : 0);
      mem.setU32(p + 12, 0);
      writeAddr(p + 16, r.addr);
      return DONE;
    },
    [OP.PIPE](req, res) {
      const [a, b] = PipeEnd.pair(k, (mem.u32(req) & 1) !== 0);
      mem.setI32(res, k.alloc(a));
      mem.setI32(Number(res) + 4, k.alloc(b));
      return DONE;
    },
    [OP.SPAWN](req, res, token) {
      const p = Number(req);
      const ptr = (i) => mem.size(p + i * S);
      const argc = ptr(2), envc = ptr(4), count = ptr(7);
      const flags = mem.u32(p + 8 * S);
      const uid = mem.u32(p + 8 * S + 4), gid = mem.u32(p + 8 * S + 8);
      const exitToken = mem.u64(p + 8 * S + 16);
      const stdio = [];
      for (let i = 0; i < count; i++) {
        const q = ptr(6) + i * 8;
        if (mem.u32(q) === 0) { stdio.push(null); continue; }
        const d = k.get(mem.i32(q + 4));
        if (!d) return -E.BADF;
        stdio.push(d);
      }
      if (!processes) return -E.PERM;
      const path = ptr(5) ? mem.cstr(ptr(5)) : '';
      const dir = fileAtCwd(path || (cwdFd >= 0 ? '.' : cwd));
      if (dir === null) return -E.NOENT;
      const detached = guard(() => detachedDot(dir.desc, dir.rel));
      if (typeof detached === 'number') return detached;
      const host = detached ? null : resolveAt(sys, dir.desc, dir.rel, true);
      if (typeof host === 'number') return host;
      const spec = {
        file: mem.cstr(ptr(0)),
        argv: mem.cstrs(ptr(1), argc),
        env: (flags & 2) ? mem.cstrs(ptr(3), envc) : byteEnv,
        cwd: host,
        cwdFd: detached ? dir.desc.nfd : null,
        stdio,
        detached: (flags & 1) !== 0, hide: (flags & 4) !== 0, verbatim: (flags & 8) !== 0,
        uid: uid === NO_ID ? null : uid, gid: gid === NO_ID ? null : gid,
      };
      const finish = begin(token);
      const exitOp = {};
      ops.set(exitToken, exitOp);
      let child = 0;
      sys.spawn(k, spec, (status, pid) => {
        if (status !== 0 && ops.get(exitToken) === exitOp) ops.delete(exitToken);
        if (status === 0) child = pid;
        finish(status, pid);
      }, (code, signum) => {
        if (ops.get(exitToken) !== exitOp) return;
        ops.delete(exitToken);
        unreaped.add(child);
        emit(exitToken, EV.EXIT, code, signum, child);
      });
      return PENDING;
    },
    [OP.KILL](req) {
      const pid = mem.i32(req), signum = mem.i32(req + 4);
      if (isSelf(pid)) {
        if (signum === 0) return 0;
        if (!(signum >= 1 && signum <= 31)) return -E.INVAL;
        return k.raise(signum);
      }
      if (pid <= 0) return -E.PERM;
      if (unreaped.has(pid)) return signum >= 0 && signum <= 31 ? 0 : -E.INVAL;
      return sys.kill(pid, signum, processes);
    },
    [OP.GETADDRINFO](req, res, token) {
      const p = Number(req);
      const str = (ptrAt, lenAt) => (mem.size(p + ptrAt) ? mem.str(mem.size(p + ptrAt), mem.size(p + lenAt)) : null);
      const spec = {
        node: str(0, S), service: str(2 * S, 3 * S),
        flags: mem.i32(p + 4 * S), family: mem.u32(p + 4 * S + 4),
        socktype: mem.u32(p + 4 * S + 8), protocol: mem.u32(p + 4 * S + 12),
      };
      const finish = begin(token);
      sys.getaddrinfo(spec, (r) => {
        if (typeof r === 'number') return finish(r);
        const canon = new TextEncoder().encode(r.canon);
        const head = 8 + ((canon.length + 7) & ~7);
        const out = new Uint8Array(head + r.entries.length * (8 + ADDR_SIZE));
        const v = new DataView(out.buffer);
        v.setUint32(0, r.entries.length, true);
        v.setUint32(4, canon.length, true);
        out.set(canon, 8);
        r.entries.forEach((e, i) => {
          const q = head + i * (8 + ADDR_SIZE);
          v.setUint32(q, e.socktype, true);
          v.setUint32(q + 4, e.socktype === 2 ? 17 : 6, true);
          out.set(addrBytes(e.addr), q + 8);
        });
        finish(0, out.length, out);
      });
      return PENDING;
    },
    [OP.GETNAMEINFO](req, res, token) {
      const spec = { flags: mem.i32(req), addr: readAddr(Number(req) + 8) };
      if (spec.addr.family !== 'inet' && spec.addr.family !== 'inet6') return -E.AFNOSUPPORT;
      const finish = begin(token);
      sys.getnameinfo(spec, (r) => {
        if (typeof r === 'number') return finish(r);
        const enc = new TextEncoder();
        const h = enc.encode(r.host), s = enc.encode(r.service);
        const out = new Uint8Array(8 + h.length + s.length);
        const v = new DataView(out.buffer);
        v.setUint32(0, h.length, true);
        v.setUint32(4, s.length, true);
        out.set(h, 8);
        out.set(s, 8 + h.length);
        finish(0, out.length, out);
      });
      return PENDING;
    },
    [OP.TAKE](req, res, token, cap) {
      const t = mem.u64(req);
      const list = results.get(t);
      if (!list || list.length === 0) return -E.NOENT;
      if (list[0].length > cap) return -E.NOBUFS;
      const r = list.shift();
      if (list.length === 0 && !watchers.has(t)) results.delete(t);
      mem.u8.set(r, Number(res));
      return DONE;
    },
    [OP.CANCEL](req) {
      const t = mem.u64(req);
      if (!ops.has(t)) return -E.NOENT;
      ops.delete(t);
      emit(t, EV.DONE, -E.CANCELED, 0);
      return DONE;
    },
    [OP.POLL](req) {
      const fd = mem.i32(req), bits = mem.u32(req + 4);
      if (bits === 0) watches.delete(fd);
      else {
        if (!k.get(fd)) return -E.BADF;
        watches.set(fd, bits);
        k.notify();
      }
      return DONE;
    },
    [OP.FDINFO](req, res) {
      const d = k.get(mem.i32(req));
      if (!d) return -E.BADF;
      mem.setU32(res, d.kind);
      return DONE;
    },
    [OP.TTY_MODE](req) {
      const d = k.get(mem.i32(req));
      if (!d) return -E.BADF;
      return sys.ttyMode(d, mem.u32(req + 4));
    },
    [OP.TTY_SIZE](req, res) {
      const d = k.get(mem.i32(req));
      if (!d) return -E.BADF;
      const r = sys.ttySize(d);
      if (typeof r === 'number') return r;
      mem.setI32(res, r.cols);
      mem.setI32(Number(res) + 4, r.rows);
      return DONE;
    },
    [OP.SIGNAL](req) {
      const signum = mem.i32(req), mode = mem.u32(req + 4);
      if (!(signum >= 1 && signum <= 31)) return -E.INVAL;
      if (mode === SIGNAL_MODE.TERMINATE) throw new Terminated(signum);
      // SIGPIPE is not taken from the host's process: the host's own write
      // to a broken pipe raises one there, and the module already gets the
      // SIGPIPE of that write (wasi.mjs).
      const { WATCHED, IGNORED, DEFER_DEFAULT } = SIGNAL_MODE;
      const listen = ((mode & (WATCHED | IGNORED | DEFER_DEFAULT)) !== 0 && signum !== SIG.PIPE) ||
        signum === SIG.USR1;
      const r = sys.signal(signum, listen, receive);
      if (r < 0) return r;
      if (mode & WATCHED) k.caught.add(signum); else k.caught.delete(signum);
      if (mode & IGNORED) k.ignored.add(signum); else k.ignored.delete(signum);
      if (mode & DEFER_DEFAULT) k.deferredSignals.add(signum); else k.deferredSignals.delete(signum);
      return 0;
    },
    // A recursive watch is refused below a preopen narrower than "/": the
    // host's recursive watcher follows links out of it.
    [OP.FS_WATCH](req, res, token) {
      const guest = mem.path(mem.size(req), mem.size(Number(req) + S));
      const recursive = (mem.u32(Number(req) + 2 * S) & 1) !== 0;
      const at = fileAtCwd(guest);
      if (at === null) return -E.NOENT;
      const target = resolvePathAt(sys, at.desc, at.rel, true);
      if (typeof target === 'number') return target;
      if (recursive && target.desc.root !== '/') return -E.NOTSUP;
      const w = sys.watch(target.path, recursive, (status, bits, name) => {
        if (watchers.get(token) !== w) return;
        if (status < 0) return emit(token, EV.FS, status, 0);
        if (name !== null) {
          if (!results.has(token)) results.set(token, []);
          results.get(token).push(name);
        }
        emit(token, EV.FS, name === null ? 0 : name.length, bits);
      });
      if (typeof w === 'number') return w;
      watchers.set(token, w);
      return DONE;
    },
    [OP.FS_UNWATCH](req) { forget(mem.u64(req)); return DONE; },
    [OP.SYSINFO](req, res) {
      const s = sys.sysinfo(is64);
      const p = Number(res);
      mem.setI32(p, s.pid);
      mem.setI32(p + 4, s.ppid);
      mem.setU32(p + 8, s.ncpu);
      mem.setU32(p + 12, s.pageSize);
      mem.setU64(p + 16, s.total);
      mem.setU64(p + 24, s.free);
      mem.setU64(p + 32, s.constrained);
      mem.setU64(p + 40, s.rss);
      mem.setU64(p + 48, s.uptimeMs);
      s.loadavg.forEach((x, i) => mem.setF64(p + 56 + 8 * i, x));
      const name = new TextEncoder().encode(s.hostname).subarray(0, 63);
      mem.u8.fill(0, p + 80, p + 144);
      mem.u8.set(name, p + 80);
      return DONE;
    },
    [OP.DUP](req, res) {
      const d = k.get(mem.i32(req));
      if (!d) return -E.BADF;
      mem.setI32(res, k.alloc(d));
      return DONE;
    },
    [OP.FD_LEASE](req, res) {
      const lease = mem.u64(req);
      const fd = mem.i32(req + 8);
      if (lease !== 0n) return leases.get(fd) === lease ? DONE : -E.BADF;
      const desc = k.get(fd);
      if (!desc) return -E.BADF;
      const copy = k.alloc(desc);
      leases.set(copy, ++nextLease);
      mem.setU64(res, nextLease);
      mem.setI32(res + 8, copy);
      return DONE;
    },
    [OP.SHUTDOWN](req) {
      const d = k.get(mem.i32(req));
      if (!d) return -E.BADF;
      if (d instanceof PipeEnd) { if (mem.u32(req + 4) & 2) d.shutdownWrite(); return DONE; }
      if (typeof d.shutdown !== 'function') return -E.NOTSOCK;
      return d.shutdown(mem.u32(req + 4));
    },
    [OP.NREAD](req, res) {
      const d = k.get(mem.i32(req));
      if (!d) return -E.BADF;
      mem.setU64(res, BigInt(d.nread()));
      return DONE;
    },
    [OP.FORGET](req) { forget(mem.u64(req)); return DONE; },
    [OP.EVENTS](req, res, token, resCap) {
      const take = taker(res, Math.floor(resCap / EVENT_SIZE), token);
      return take === null ? -E.INVAL : take();
    },
    [OP.STAT](req, res) {
      return guard(() => {
        const t = pathTarget(req, false, true);
        if (typeof t === 'number') return t;
        let st;
        if (t.desc) st = typeof t.desc.stat === 'function' ? t.desc.stat() : streamStat(t.desc);
        else st = (t.follow ? sys.fs.statSync : sys.fs.lstatSync)(t.path, { bigint: true });
        writeStat(res, st);
        return DONE;
      });
    },
    [OP.CHMOD](req) {
      const t = pathTarget(req);
      if (typeof t === 'number') return t;
      const mode = mem.u32(req + PATH_HDR) & 0o7777;
      return guard(() => {
        if (t.desc) {
          const nfd = nativeFd(t.desc);
          if (nfd !== null) sys.fs.fchmodSync(nfd, mode);
        } else if (t.follow) sys.fs.chmodSync(t.path, mode);
        else if (typeof sys.fs.lchmodSync === 'function') sys.fs.lchmodSync(t.path, mode);
        else return -E.NOTSUP;
        return DONE;
      });
    },
    [OP.CHOWN](req) {
      const t = pathTarget(req);
      if (typeof t === 'number') return t;
      const id = (v, host) => v === NO_ID ? -1 : swapOwnerId(v, host);
      const uid = id(mem.u32(req + PATH_HDR), hostUid);
      const gid = id(mem.u32(req + PATH_HDR + 4), hostGid);
      return guard(() => {
        if (t.desc) {
          const nfd = nativeFd(t.desc);
          if (nfd !== null) sys.fs.fchownSync(nfd, uid, gid);
        } else (t.follow ? sys.fs.chownSync : sys.fs.lchownSync)(t.path, uid, gid);
        return DONE;
      });
    },
    [OP.ACCESS](req) {
      const t = pathTarget(req, true);
      if (typeof t === 'number') return t;
      if (t.desc) return -E.INVAL;
      const bits = mem.u32(req + PATH_HDR);
      const C = sys.fs.constants;
      const mode = (bits & 4 ? C.R_OK : 0) | (bits & 2 ? C.W_OK : 0) | (bits & 1 ? C.X_OK : 0);
      return guard(() => (sys.fs.accessSync(t.path, mode || C.F_OK), DONE));
    },
    [OP.STATFS](req, res) {
      const t = pathTarget(req, true);
      if (typeof t === 'number') return t;
      if (t.desc) return -E.INVAL;
      return guard(() => {
        const st = sys.fs.statfsSync(t.path, { bigint: true });
        const p = Number(res);
        [st.type, st.bsize, st.blocks, st.bfree, st.bavail, st.files, st.ffree]
          .forEach((v, i) => mem.setU64(p + 8 * i, BigInt(v)));
        return DONE;
      });
    },
    [OP.OPEN](req, res) {
      const d = k.get(mem.i32(req));
      if (!d) return -E.BADF;
      const pflags = mem.u32(req + 4);
      if (pflags & PATH_EMPTY) return -E.INVAL;
      const f = mem.u32(req + PATH_HDR), mode = mem.u32(req + PATH_HDR + 4) & 0o7777;
      const r = openAt(sys, d, mem.path(mem.size(req + 8), mem.size(req + 8 + S)), {
        read: (f & OPEN.READ) !== 0, write: (f & OPEN.WRITE) !== 0,
        creat: (f & OPEN.CREAT) !== 0, excl: (f & OPEN.EXCL) !== 0, trunc: (f & OPEN.TRUNC) !== 0,
        directory: (f & OPEN.DIRECTORY) !== 0, append: (f & OPEN.APPEND) !== 0,
        nonblock: (f & OPEN.NONBLOCK) !== 0, sync: (f & OPEN.SYNC) !== 0, dsync: (f & OPEN.DSYNC) !== 0,
        follow: (pflags & PATH_FOLLOW) !== 0,
      }, mode);
      if (typeof r === 'number') return r;
      mem.setI32(res, k.alloc(r));
      return DONE;
    },
    [OP.CHDIR](req, res) {
      return guard(() => {
        const d = k.get(mem.i32(req));
        if (!d) return -E.BADF;
        if (!d.mount) return -E.PERM;
        const rel = pathRecord(req);
        if (!detachedDot(d, rel) || d !== k.get(cwdFd)) {
          const next = openAt(sys, d, rel, { directory: true, follow: true, search: true });
          if (typeof next === 'number') return next;
          next.cwd = k;
          try {
            next.path = sys.directoryPath?.(next.nfd, false, next.path) ?? next.path;
            const name = cwdGuestPath(sys, next);
            if (typeof name === 'number') return name;
            const old = cwdFd;
            cwdFd = k.alloc(next);
            if (old >= 0) k.close(old);
          } finally {
            if (next.refs === 0) next.release();
          }
        }
        mem.setI32(res, cwdFd);
        return DONE;
      });
    },
    [OP.CWD](req, res, token, resCap) {
      const d = k.get(cwdFd);
      if (cwdFd >= 0 && !d?.cwd) return -E.BADF;
      const path = d ? cwdGuestPath(sys, d) : '/';
      if (typeof path === 'number') return path;
      const size = path.length + 1;
      if (resCap === 0) return size;
      if (resCap < size) return -E.RANGE;
      mem.u8.set(stringBytes(path + '\0'), Number(res));
      return DONE;
    },
    [OP.MKDIR](req) {
      const t = pathTarget(req);
      if (typeof t === 'number') return t;
      if (t.desc) return -E.INVAL;
      const mode = mem.u32(req + PATH_HDR) & 0o7777;
      return guard(() => (sys.fs.mkdirSync(t.path, { mode }), DONE));
    },
    [OP.DUP2](req, res) {
      const r = k.dup2(mem.i32(req), mem.i32(req + 4));
      if (r < 0) return r;
      mem.setI32(res, r);
      return DONE;
    },
    [OP.IFADDRS](req, res, token, resCap) {
      if (resCap < 8) return -E.NOBUFS;
      const list = sys.interfaces();
      const p = Number(res);
      const fit = Math.min(list.length, Math.floor((resCap - 8) / IFADDR_SIZE));
      mem.setU32(p, list.length);
      mem.setU32(p + 4, 0);
      const enc = new TextEncoder();
      for (let i = 0; i < fit; i++) {
        const e = list[i], q = p + 8 + i * IFADDR_SIZE;
        mem.u8.fill(0, q, q + IFADDR_SIZE);
        mem.u8.set(enc.encode(e.name).subarray(0, 15), q);
        mem.setU32(q + 16, e.index);
        mem.setU32(q + 20, e.internal ? 1 : 0);
        mem.u8.set(e.mac.slice(0, 6), q + 24);
        writeAddr(q + 32, { family: e.family, address: e.address, port: 0 });
        writeAddr(q + 32 + ADDR_SIZE, { family: e.family, address: e.netmask, port: 0 });
        if (e.family === 'inet6') mem.setU32(q + 32 + 8, e.scopeid ?? 0);
      }
      return DONE;
    },
    [OP.MCAST](req) {
      const d = k.get(mem.i32(req));
      if (!d) return -E.BADF;
      if (typeof d.mcast !== 'function') return -E.NOPROTOOPT;
      const p = Number(req);
      const iface = readAddr(p + 8 + 2 * ADDR_SIZE);
      return d.mcast(mem.u32(p + 4), readAddr(p + 8), readAddr(p + 8 + ADDR_SIZE), iface);
    },
    [OP.HOME](req, res, token, resCap) {
      const size = home.length + 1;
      if (resCap === 0) return size;
      if (resCap < size) return -E.NOBUFS;
      const p = Number(res);
      mem.u8.set(home, p);
      mem.u8[p + home.length] = 0;
      return DONE;
    },
  };

  function forget(token) {
    ops.delete(token);
    results.delete(token);
    syncOps.delete(token);
    syncDone.delete(token);
    const w = watchers.get(token);
    if (w) { watchers.delete(token); w.close(); }
    for (let i = queue.length - 1; i >= 0; i--) {
      if (queue[i].token === token && queue[i].kind !== EV.READY && queue[i].kind !== EV.WAKE) {
        if (queue[i].kind === EV.EXIT) unreaped.delete(queue[i].pid);
        queue.splice(i, 1);
      }
    }
  }

  function io(op, req, reqLen, res, resCap, token) {
    const code = (op & ~IO_SYNC) >>> 0;
    if (code === HTTP_IO) return http ? http(unsigned(req), unsigned(reqLen), unsigned(res), unsigned(resCap)) : -E.NOSYS;
    const h = handlers[code];
    if (!h) return -E.NOSYS;
    token = BigInt.asUintN(64, token);
    const sync = (op & IO_SYNC) !== 0;
    if (sync && (op & ~IO_SYNC) === OP.EVENTS) return -E.INVAL;
    if (sync) {
      if (token === 0n || syncOps.has(token) || syncDone.has(token)) return -E.INVAL;
      syncOps.add(token);
    }
    const r = h(unsigned(req), unsigned(res), token, unsigned(resCap));
    if (sync && r !== PENDING) syncOps.delete(token);
    return r;
  }

  const clearWatch = k.onClose;
  k.onClose = (fd) => {
    clearWatch(fd);
    leases.delete(fd);
  };

  // Whether the module watches fd for readiness to read.
  const watching = (fd) => ((watches.get(fd) ?? 0) & POLL.IN) !== 0;
  // The descriptors the module watches for readiness to read.
  const watchedForReading = () => [...watches.keys()].filter(watching);

  // Releases what this module holds at the host: watches, pending
  // operations and their results, and the event queue.
  function dispose() {
    for (const h of immediates) sys.clearImmediate(h);
    immediates.clear();
    for (const w of watchers.values()) try { w.close(); } catch {}
    watchers.clear();
    ops.clear();
    results.clear();
    syncOps.clear();
    syncDone.clear();
    watches.clear();
    queue.length = 0;
    unreaped.clear();
    woken = false;
    k.caught.clear();
    k.ignored.clear();
    k.onCaught = null;
  }

  return { imports: { wait: k.suspending(wait), wake, io }, watching, watchedForReading, dispose };
}

export { KIND };
