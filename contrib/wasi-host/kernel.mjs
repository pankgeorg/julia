// This file is a part of Julia. License is MIT: https://julialang.org/license

// The platform-neutral part of the host: WASI errno numbers, access to the
// module's memory at either width, the descriptor table shared by WASI and
// the libuv import module, in-memory pipes, and waiting for state changes.
// Nothing here uses a Node API.

export const ERRNO_NAMES = [
  'SUCCESS', '2BIG', 'ACCES', 'ADDRINUSE', 'ADDRNOTAVAIL', 'AFNOSUPPORT', 'AGAIN',
  'ALREADY', 'BADF', 'BADMSG', 'BUSY', 'CANCELED', 'CHILD', 'CONNABORTED',
  'CONNREFUSED', 'CONNRESET', 'DEADLK', 'DESTADDRREQ', 'DOM', 'DQUOT', 'EXIST',
  'FAULT', 'FBIG', 'HOSTUNREACH', 'IDRM', 'ILSEQ', 'INPROGRESS', 'INTR', 'INVAL',
  'IO', 'ISCONN', 'ISDIR', 'LOOP', 'MFILE', 'MLINK', 'MSGSIZE', 'MULTIHOP',
  'NAMETOOLONG', 'NETDOWN', 'NETRESET', 'NETUNREACH', 'NFILE', 'NOBUFS', 'NODEV',
  'NOENT', 'NOEXEC', 'NOLCK', 'NOLINK', 'NOMEM', 'NOMSG', 'NOPROTOOPT', 'NOSPC',
  'NOSYS', 'NOTCONN', 'NOTDIR', 'NOTEMPTY', 'NOTRECOVERABLE', 'NOTSOCK', 'NOTSUP',
  'NOTTY', 'NXIO', 'OVERFLOW', 'OWNERDEAD', 'PERM', 'PIPE', 'PROTO',
  'PROTONOSUPPORT', 'PROTOTYPE', 'RANGE', 'ROFS', 'SPIPE', 'SRCH', 'STALE',
  'TIMEDOUT', 'TXTBSY', 'XDEV', 'NOTCAPABLE',
];
export const E = Object.fromEntries(ERRNO_NAMES.map((name, i) => [name, i]));

// The WASI errno for a host error carrying a POSIX code name ("ENOENT").
export function errnoOf(error) {
  const code = error?.code;
  if (typeof code === 'string' && code.startsWith('E')) {
    const name = code.slice(1);
    if (name in E) return E[name];
    if (name === 'WOULDBLOCK') return E.AGAIN;
    if (name === 'OPNOTSUPP') return E.NOTSUP;
  }
  return E.IO;
}

// WASI file types.
export const FT = {
  UNKNOWN: 0, BLOCK: 1, CHAR: 2, DIR: 3, FILE: 4, DGRAM: 5, STREAM: 6, SYMLINK: 7,
};

// Readiness bits of the import module (UV__WASI_POLL_*).
export const POLL = { IN: 1, OUT: 2, ERR: 4, HUP: 8 };

// Descriptor kinds reported by FDINFO (UV__WASI_KIND_*).
export const KIND = { UNKNOWN: 0, FILE: 1, TTY: 2, PIPE: 3, TCP: 4, UDP: 5, LOCAL: 6 };

export class ExitStatus extends Error {
  constructor(code) { super(`exit ${code}`); this.code = code; }
}

// The module ended by the default action of signal `signal`: its status is
// 128 + signal, as a shell reports a process a signal ended.
export class Terminated extends ExitStatus {
  constructor(signal, force = false) {
    super(128 + signal);
    this.signal = signal;
    this.force = force;
  }
}

// Signal numbers as the module's libc defines them (Linux's), 1 to 31.
export const SIG = {
  HUP: 1, INT: 2, QUIT: 3, ILL: 4, TRAP: 5, ABRT: 6, BUS: 7, FPE: 8, KILL: 9, USR1: 10,
  SEGV: 11, USR2: 12, PIPE: 13, ALRM: 14, TERM: 15, STKFLT: 16, CHLD: 17, CONT: 18, STOP: 19,
  TSTP: 20, TTIN: 21, TTOU: 22, URG: 23, XCPU: 24, XFSZ: 25, VTALRM: 26, PROF: 27, WINCH: 28,
  IO: 29, PWR: 30, SYS: 31,
};
export const SIGNAL_EXIT_GRACE = 1000;

// What signal `signum` does to a module that neither catches nor ignores
// it: 'ignore', 'stop' (the host cannot suspend a module), or 'terminate'
// (also for the signals whose POSIX default writes a core image).
export function defaultAction(signum) {
  switch (signum) {
    case SIG.CHLD: case SIG.CONT: case SIG.URG: case SIG.WINCH: return 'ignore';
    case SIG.STOP: case SIG.TSTP: case SIG.TTIN: case SIG.TTOU: return 'stop';
    default: return 'terminate';
  }
}

// A pointer or size argument of an import as an unsigned Number: wasm32
// passes i32 (a Number, negative from 2 GiB up), wasm64 passes i64 (a
// signed BigInt).
export const unsigned = (v) => {
  if (typeof v === 'bigint') return Number(BigInt.asUintN(64, v));
  return v < 0 ? v + 4294967296 : v;
};

// A byte string has one code unit per byte, so slash and dot can be tested
// directly without decoding the components of a path.
export function byteString(bytes) {
  let s = '';
  for (let i = 0; i < bytes.length; i += 4096)
    s += String.fromCharCode(...bytes.subarray(i, i + 4096));
  return s;
}
export const byteText = (s) => byteString(new TextEncoder().encode(s));
export const stringBytes = (s) => Uint8Array.from(s, (c) => c.charCodeAt(0));
export const environmentBytes = (env) => Array.isArray(env) ? env
  : Object.entries(env).map(([k, v]) => byteText(`${k}=${v}`));

// Linear memory at either width. Pointer and size arguments of imports are
// BigInt on wasm64 and Number on wasm32; `size_t` and pointers stored in
// memory are 8 or 4 bytes. Records are little-endian. Every address taken
// here goes through `unsigned`, so arguments may be passed as received.
export class Memory {
  constructor(is64, memory) {
    this.is64 = is64;
    this.S = is64 ? 8 : 4;
    this.memory = memory;
  }
  get buffer() { return this.memory().buffer; }
  get dv() { return new DataView(this.memory().buffer); }
  get u8() { return new Uint8Array(this.memory().buffer); }
  bytes(p, n) { return new Uint8Array(this.memory().buffer, unsigned(p), unsigned(n)); }
  copy(p, n) { return this.bytes(p, n).slice(); }
  u8at(p) { return this.dv.getUint8(unsigned(p)); }
  u16(p) { return this.dv.getUint16(unsigned(p), true); }
  u32(p) { return this.dv.getUint32(unsigned(p), true); }
  i32(p) { return this.dv.getInt32(unsigned(p), true); }
  u64(p) { return this.dv.getBigUint64(unsigned(p), true); }
  i64(p) { return this.dv.getBigInt64(unsigned(p), true); }
  f64(p) { return this.dv.getFloat64(unsigned(p), true); }
  size(p) { return this.is64 ? Number(this.u64(p)) : this.u32(p); }
  setU8(p, v) { this.dv.setUint8(unsigned(p), v); }
  setU16(p, v) { this.dv.setUint16(unsigned(p), v, true); }
  setU32(p, v) { this.dv.setUint32(unsigned(p), v >>> 0, true); }
  setI32(p, v) { this.dv.setInt32(unsigned(p), v | 0, true); }
  setU64(p, v) { this.dv.setBigUint64(unsigned(p), BigInt.asUintN(64, BigInt(v)), true); }
  setF64(p, v) { this.dv.setFloat64(unsigned(p), v, true); }
  setSize(p, v) { if (this.is64) this.setU64(p, v); else this.setU32(p, v); }
  str(p, n) { return new TextDecoder().decode(this.bytes(p, n)); }
  path(p, n) { return byteString(this.bytes(p, n)); }
  cstr(p) {
    const u8 = this.u8;
    const b = unsigned(p);
    let e = b;
    while (u8[e] !== 0) e++;
    return byteString(u8.subarray(b, e));
  }
  // An array of {pointer, size} pairs.
  iovecs(p, count) {
    const out = [];
    for (let i = 0; i < Number(count); i++) {
      const base = unsigned(p) + i * 2 * this.S;
      out.push([this.size(base), this.size(base + this.S)]);
    }
    return out;
  }
  // A NULL-terminated or counted array of C strings.
  cstrs(p, count) {
    const out = [];
    for (let i = 0; i < count; i++) out.push(this.cstr(this.size(unsigned(p) + i * this.S)));
    return out;
  }
}

// An open file description: what descriptors (and children) refer to.
export class Desc {
  constructor(kind, filetype) {
    this.kind = kind;
    this.filetype = filetype;
    this.refs = 0;
    this.nonblock = false;
    this.append = false;
    this.canRead = true;
    this.canWrite = true;
  }
  // Bytes read into `u8`, or -errno; -E.AGAIN when nothing is there yet.
  read(u8) { return -E.BADF; }
  // Bytes taken from `u8`, or -errno; -E.AGAIN when full. With `all` (a
  // write in blocking mode) a stream takes every byte, past its capacity,
  // rather than make the writer wait.
  write(u8, all = false) { return -E.BADF; }
  poll() { return 0; }
  nread() { return 0; }
  release() {}
}

// The descriptor table, the preopened directories, and waiting for any
// change of state: sources call notify(); waiters await changed() or
// until() and look again.
//
// Suspensions: every suspending import is made with suspending(), so the
// kernel knows when the module is suspended in the host (waiting > 0) and
// how often it has resumed. onIdle(true) is called when the first
// suspension starts and onIdle(false) when the last one ends.
//
// Interrupts: interrupt() hands one to the module (onInterrupt) only while
// the module is suspended in the host; otherwise it is kept until the
// module next enters a wait (safePoint()). `interrupts` counts requests
// delivered to the module, so a wait can end when one arrives.
//
// Signals the module sends itself never reach the host's process: raise()
// gives a caught signal to onCaught (the module's event loop), drops an
// ignored one, hands SIGINT to the interrupt path when there is one, and
// otherwise takes the default action. The module can defer a fatal default
// to its next safe poll. A second such signal, or a grace period that expires
// while the host can run, ends the module as if the default happened at once.
// A synchronous raise throws Terminated; the loader ends an asynchronous run
// through onTerminate.
export class Kernel {
  constructor() {
    this.fds = [];
    this.waiters = new Set();
    this.preopens = [];      // [{guest, desc}], longest guest name first
    this.prestat = [];       // fd -> guest name, for preopened slots
    this.waiting = 0;
    this.resumes = 0;
    this.onIdle = null;
    this.closed = false;
    this.stopped = false;
    this.interrupts = 0;
    this.interruptPending = false;
    this.onInterrupt = null;
    this.reading = new Map(); // fd -> preview1 calls waiting to read it
    this.yields = 0;          // waits with deadline 0 (the module yields)
    this.onClose = null;      // called with a descriptor number closed
    this.caught = new Set();  // signals the module's event loop watches
    this.ignored = new Set(); // signals the module ignores
    this.deferredSignals = new Set();
    this.signalExitTimer = null;
    this.signalExitGrace = SIGNAL_EXIT_GRACE;
    this.onCaught = null;
    this.onSignalExit = null;
    this.onTerminate = null;
  }
  // Signal `signum` (1 to 31) sent by the module to itself: 0, -errno, or
  // throws Terminated.
  raise(signum) {
    if (signum === SIG.KILL) throw new Terminated(signum);
    const action = this.action(signum);
    if (action === 'catch') { this.onCaught?.(signum); return 0; }
    // As a handler runs before raise() returns: the interrupt is the
    // module's before the import that raised it returns.
    if (action === 'interrupt') { if (!this.closed && !this.stopped) this.deliverInterrupt(); return 0; }
    if (action === 'defer') {
      if (this.requestSignalExit(signum)) return 0;
      throw new Terminated(signum, true);
    }
    if (action === 'terminate') throw new Terminated(signum);
    return action === 'stop' ? -E.NOSYS : 0;
  }
  // Signal `signum` from another process.
  receive(signum) {
    if (this.closed) return;
    const action = this.action(signum);
    if (this.stopped) {
      if (action === 'defer') this.onTerminate?.(signum, true);
      return;
    }
    if (action === 'catch') this.onCaught?.(signum);
    else if (action === 'interrupt') this.interrupt();
    else if (action === 'defer') {
      if (!this.requestSignalExit(signum)) this.onTerminate?.(signum, true);
    }
    else if (action === 'terminate') this.onTerminate?.(signum);
  }
  action(signum) {
    if (signum === SIG.STOP) return 'stop';
    if (this.caught.has(signum)) return 'catch';
    if (this.ignored.has(signum)) return 'ignore';
    if (signum === SIG.INT && this.onInterrupt) return 'interrupt';
    if (this.deferredSignals.has(signum)) return 'defer';
    return defaultAction(signum);
  }
  requestSignalExit(signum) {
    if (this.closed || this.stopped || this.signalExitTimer !== null ||
        !this.onSignalExit?.(signum)) return false;
    if (this.onTerminate !== null)
      this.signalExitTimer = setTimeout(() => this.onTerminate?.(signum, true), this.signalExitGrace);
    this.interrupts++;
    this.notify();
    return true;
  }
  // Records a preopened directory under its name in the module (absolute).
  // The name belongs to the descriptor slot: replacing or closing that
  // descriptor removes it.
  preopen(guest, desc, from = 3) {
    const fd = this.alloc(desc, from);
    this.prestat[fd] = guest;
    const mount = { guest: byteText(guest), desc, fd };
    desc.mount = mount;
    this.preopens.push(mount);
    this.preopens.sort((a, b) => b.guest.length - a.guest.length);
    return fd;
  }
  interrupt() {
    if (this.closed || this.stopped || !this.onInterrupt) return;
    if (this.waiting > 0) this.deliverInterrupt();
    else this.interruptPending = true;
  }
  deliverInterrupt() {
    this.interruptPending = false;
    this.interrupts++;
    this.onInterrupt();
    this.notify();
  }
  safePoint() { if (this.interruptPending && !this.closed) this.deliverInterrupt(); }
  // Counts preview1 calls waiting to read fd while `p` (a promise) runs.
  readingWhile(fds, p) {
    for (const fd of fds) this.reading.set(fd, (this.reading.get(fd) ?? 0) + 1);
    const done = () => {
      for (const fd of fds) {
        const c = this.reading.get(fd) - 1;
        if (c === 0) this.reading.delete(fd); else this.reading.set(fd, c);
      }
    };
    p.then(done, done);
    return p;
  }
  // A WebAssembly.Suspending import calling f, which returns a value (no
  // suspension) or a promise of one (a suspension).
  suspending(f) {
    const g = (...args) => {
      const r = f(...args);
      if (!(r instanceof Promise)) return r;
      if (this.waiting++ === 0 && this.onIdle) this.onIdle(true);
      const resume = (settle) => {
        if (this.closed || this.stopped) return new Promise(() => {});
        this.resumes++;
        if (--this.waiting === 0 && this.onIdle) this.onIdle(false);
        return settle();
      };
      return r.then((v) => resume(() => v), (e) => resume(() => { throw e; }));
    };
    Object.defineProperty(g, 'name', { value: f.name });
    return new WebAssembly.Suspending(g);
  }
  get(fd) { return fd >= 0 ? this.fds[fd] : undefined; }
  alloc(desc, from = 0) {
    let fd = from;
    while (this.fds[fd] !== undefined) fd++;
    return this.set(fd, desc);
  }
  set(fd, desc) {
    desc.refs++;
    if (this.fds[fd] !== undefined) this.close(fd);
    this.fds[fd] = desc;
    return fd;
  }
  close(fd) {
    const desc = this.fds[fd];
    if (desc === undefined) return -E.BADF;
    this.fds[fd] = undefined;
    if (this.onClose) this.onClose(fd);
    if (this.prestat[fd] !== undefined) {
      delete this.prestat[fd];
      this.preopens = this.preopens.filter((p) => p.fd !== fd);
    }
    this.unref(desc);
    return 0;
  }
  ref(desc) { desc.refs++; }
  unref(desc) {
    if (--desc.refs === 0) {
      desc.release();
      this.notify();
    }
  }
  // dup2: `to` refers to the object of `from`; what it referred to before
  // is closed.
  dup2(from, to) {
    const desc = this.fds[from];
    if (desc === undefined || !(to >= 0 && to < 0x7fffffff)) return -E.BADF;
    if (from === to) return to;
    this.set(to, desc);
    return to;
  }
  // Nothing that waits resumes any more; descriptors stay open, so that
  // output already written can still drain, within the fatal signal's grace.
  stop() {
    this.stopped = true;
    this.interruptPending = false;
  }
  // Closes every descriptor and the kernel: what waits is dropped, and
  // never resumes.
  closeAll() {
    this.stop();
    clearTimeout(this.signalExitTimer);
    this.signalExitTimer = null;
    this.closed = true;
    for (const w of this.waiters) w.cancel?.();
    this.waiters = new Set();
    for (let fd = 0; fd < this.fds.length; fd++) if (this.fds[fd] !== undefined) this.close(fd);
    this.preopens = [];
  }
  renumber(from, to) {
    const desc = this.fds[from];
    if (desc === undefined || this.fds[to] === undefined) return -E.BADF;
    if (from === to) return 0;
    this.close(to);
    this.fds[to] = desc;
    this.fds[from] = undefined;
    if (this.onClose) this.onClose(from);
    if (this.prestat[from] !== undefined) {
      this.prestat[to] = this.prestat[from];
      delete this.prestat[from];
      for (const p of this.preopens) if (p.fd === from) p.fd = to;
    }
    return 0;
  }
  notify() {
    const w = this.waiters;
    if (w.size === 0) return;
    this.waiters = new Set();
    for (const resolve of w) resolve();
  }
  // Once the kernel is closed nothing that waits resumes: a module
  // suspended in the host stays suspended.
  changed() {
    if (this.closed) return new Promise(() => {});
    return new Promise((resolve) => this.waiters.add(resolve));
  }
  // Resolves at the next notify() or after `ms` milliseconds (Infinity: no
  // limit), whichever comes first; neither outlives the promise.
  until(ms, onTimeout = null) {
    if (this.closed) return new Promise(() => {});
    return new Promise((resolve) => {
      let timer = null;
      const done = () => {
        if (timer !== null) clearTimeout(timer);
        this.waiters.delete(done);
        resolve();
      };
      done.cancel = () => { if (timer !== null) clearTimeout(timer); };
      this.waiters.add(done);
      if (ms !== Infinity) timer = setTimeout(() => {
        onTimeout?.();
        done();
      }, ms);
    });
  }
  untilDeadline(deadline, sys) {
    if (deadline === null) return this.until(Infinity);
    if (sys.advanceClock) return this.until(0, () => sys.advanceClock(deadline));
    return this.until(Math.max(0, Math.ceil(Number(deadline - sys.monotonicNs()) / 1e6)));
  }
  // Calls `attempt` until it returns something other than -E.AGAIN, waiting
  // for a change between attempts. Returns the value or a promise of it.
  retry(attempt) {
    const r = attempt();
    if (r !== -E.AGAIN) return r;
    return (async () => {
      for (;;) {
        await this.changed();
        const v = attempt();
        if (v !== -E.AGAIN) return v;
      }
    })();
  }
}

// One end of an in-memory pipe or socket pair. Data written to an end is
// queued at its peer. An end handed to a child process is connected to the
// child's stream with attachSink()/attachSource().
const PIPE_CAPACITY = 65536;

export class PipeEnd extends Desc {
  constructor(kernel, kind) {
    super(kind, FT.STREAM);
    this.k = kernel;
    this.queue = [];
    this.queued = 0;
    this.peer = null;
    this.eof = false;        // the peer will write no more
    this.released = false;
    this.sink = null;        // where data arriving at this end goes instead
    this.sinkBacklog = () => 0;
    this.onEof = null;
    this.sharedInput = null;
    this.drainListeners = new Set();
  }
  static pair(kernel, duplex) {
    const a = new PipeEnd(kernel, duplex ? KIND.LOCAL : KIND.PIPE);
    const b = new PipeEnd(kernel, duplex ? KIND.LOCAL : KIND.PIPE);
    a.peer = b;
    b.peer = a;
    if (!duplex) {
      a.canWrite = false;
      b.canRead = false;
    }
    return [a, b];
  }
  backlog() { return this.queued + this.sinkBacklog(); }
  readClosed() { return this.sharedInput ? this.sharedInput.error !== 0 : this.released; }
  notifyDrain() {
    if (this.readClosed() || this.backlog() < PIPE_CAPACITY) {
      for (const resume of this.drainListeners) resume();
    }
    if (this.readClosed()) this.drainListeners.clear();
    this.k.notify();
  }
  deliver(chunk) {
    if (chunk.length === 0) return;
    const accepted = this.sink?.(chunk);
    if (!this.sink) { this.queue.push(chunk); this.queued += chunk.length; }
    this.k.notify();
    return accepted ?? chunk.length;
  }
  markEof() {
    if (this.eof) return;
    this.eof = true;
    if (this.onEof) this.onEof();
    this.k.notify();
  }
  read(u8) {
    if (!this.canRead) return -E.BADF;
    if (this.sharedInput) return this.sharedInput.read(u8);
    if (this.queued === 0) return this.eof ? 0 : -E.AGAIN;
    let n = 0;
    while (n < u8.length && this.queue.length > 0) {
      const head = this.queue[0];
      const take = Math.min(head.length, u8.length - n);
      u8.set(head.subarray(0, take), n);
      n += take;
      if (take === head.length) this.queue.shift();
      else this.queue[0] = head.subarray(take);
    }
    this.queued -= n;
    this.notifyDrain();
    return n;
  }
  write(u8, all = false) {
    if (!this.canWrite) return -E.BADF;
    const p = this.peer;
    if (this.broken()) return -(p?.sharedInput?.error || E.PIPE);
    if (u8.length === 0) return 0;
    if (all && p.sharedInput) return p.sharedInput.writeBlocking(u8);
    const room = all ? u8.length : PIPE_CAPACITY - p.backlog();
    if (room <= 0) return -E.AGAIN;
    const n = Math.min(room, u8.length);
    return p.deliver(u8.slice(0, n));
  }
  // A child's output, taken whole. Returns whether the reader has room for
  // more; null once there is no reader (the writer is then owed EPIPE).
  writeAll(chunk) {
    if (this.broken()) return null;
    this.peer.deliver(chunk);
    return this.broken() ? null : this.peer.backlog() < PIPE_CAPACITY;
  }
  broken() { return this.peer === null || this.peer.readClosed(); }
  shutdownWrite() { if (this.peer) this.peer.markEof(); }
  poll() {
    let bits = 0;
    if (this.canRead) {
      if (this.sharedInput) return this.sharedInput.poll();
      if (this.queued > 0 || this.eof) bits |= POLL.IN;
      if (this.eof && this.queued === 0) bits |= POLL.HUP;
    }
    if (this.canWrite) {
      const p = this.peer;
      if (this.broken()) bits |= POLL.OUT | POLL.ERR;
      else if (p.backlog() < PIPE_CAPACITY) bits |= POLL.OUT;
    }
    return bits;
  }
  nread() { return this.queued; }
  release() {
    this.released = true;
    if (this.sharedInput) {
      this.sharedInput.release();
      return;
    }
    this.queue = [];
    this.queued = 0;
    this.shutdownWrite();
    this.notifyDrain();
  }
}
