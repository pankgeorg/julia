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

// Linear memory at either width. Pointer and size arguments of imports are
// BigInt on wasm64 and Number on wasm32; `size_t` and pointers stored in
// memory are 8 or 4 bytes. Records are little-endian.
export class Memory {
  constructor(is64, memory) {
    this.is64 = is64;
    this.S = is64 ? 8 : 4;
    this.memory = memory;
  }
  get buffer() { return this.memory().buffer; }
  get dv() { return new DataView(this.memory().buffer); }
  get u8() { return new Uint8Array(this.memory().buffer); }
  bytes(p, n) { return new Uint8Array(this.memory().buffer, Number(p), Number(n)); }
  copy(p, n) { return this.bytes(p, n).slice(); }
  u8at(p) { return this.dv.getUint8(Number(p)); }
  u16(p) { return this.dv.getUint16(Number(p), true); }
  u32(p) { return this.dv.getUint32(Number(p), true); }
  i32(p) { return this.dv.getInt32(Number(p), true); }
  u64(p) { return this.dv.getBigUint64(Number(p), true); }
  i64(p) { return this.dv.getBigInt64(Number(p), true); }
  f64(p) { return this.dv.getFloat64(Number(p), true); }
  size(p) { return this.is64 ? Number(this.u64(p)) : this.u32(p); }
  setU8(p, v) { this.dv.setUint8(Number(p), v); }
  setU16(p, v) { this.dv.setUint16(Number(p), v, true); }
  setU32(p, v) { this.dv.setUint32(Number(p), v >>> 0, true); }
  setI32(p, v) { this.dv.setInt32(Number(p), v | 0, true); }
  setU64(p, v) { this.dv.setBigUint64(Number(p), BigInt.asUintN(64, BigInt(v)), true); }
  setF64(p, v) { this.dv.setFloat64(Number(p), v, true); }
  setSize(p, v) { if (this.is64) this.setU64(p, v); else this.setU32(p, v); }
  str(p, n) { return new TextDecoder().decode(this.bytes(p, n)); }
  cstr(p) {
    const u8 = this.u8;
    let e = Number(p);
    while (u8[e] !== 0) e++;
    return new TextDecoder().decode(u8.subarray(Number(p), e));
  }
  // An array of {pointer, size} pairs.
  iovecs(p, count) {
    const out = [];
    for (let i = 0; i < Number(count); i++) {
      const base = Number(p) + i * 2 * this.S;
      out.push([this.size(base), this.size(base + this.S)]);
    }
    return out;
  }
  // A NULL-terminated or counted array of C strings.
  cstrs(p, count) {
    const out = [];
    for (let i = 0; i < count; i++) out.push(this.cstr(this.size(Number(p) + i * this.S)));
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
  // Bytes taken from `u8`, or -errno; -E.AGAIN when full.
  write(u8) { return -E.BADF; }
  poll() { return 0; }
  nread() { return 0; }
  release() {}
}

// Waiting for any change of state. Sources call notify(); waiters await
// changed() and look again.
export class Kernel {
  constructor() {
    this.fds = [];
    this.waiters = [];
  }
  get(fd) { return fd >= 0 ? this.fds[fd] : undefined; }
  alloc(desc, from = 0) {
    let fd = from;
    while (this.fds[fd] !== undefined) fd++;
    return this.set(fd, desc);
  }
  set(fd, desc) {
    if (this.fds[fd] !== undefined) this.close(fd);
    this.fds[fd] = desc;
    desc.refs++;
    return fd;
  }
  close(fd) {
    const desc = this.fds[fd];
    if (desc === undefined) return -E.BADF;
    this.fds[fd] = undefined;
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
  renumber(from, to) {
    const desc = this.fds[from];
    if (desc === undefined || this.fds[to] === undefined) return -E.BADF;
    if (from === to) return 0;
    this.close(to);
    this.fds[to] = desc;
    this.fds[from] = undefined;
    return 0;
  }
  notify() {
    const w = this.waiters;
    if (w.length === 0) return;
    this.waiters = [];
    for (const resolve of w) resolve();
  }
  changed() { return new Promise((resolve) => this.waiters.push(resolve)); }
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
    this.onDrain = null;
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
  deliver(chunk) {
    if (chunk.length === 0) return;
    if (this.sink) this.sink(chunk);
    else { this.queue.push(chunk); this.queued += chunk.length; }
    this.k.notify();
  }
  markEof() {
    if (this.eof) return;
    this.eof = true;
    if (this.onEof) this.onEof();
    this.k.notify();
  }
  read(u8) {
    if (!this.canRead) return -E.BADF;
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
    if (this.onDrain) this.onDrain();
    if (this.peer) this.k.notify();
    return n;
  }
  write(u8) {
    if (!this.canWrite) return -E.BADF;
    const p = this.peer;
    if (p === null || p.released) return -E.PIPE;
    const room = PIPE_CAPACITY - p.backlog();
    if (room <= 0) return -E.AGAIN;
    const n = Math.min(room, u8.length);
    p.deliver(u8.slice(0, n));
    return n;
  }
  // Writes from a child's stream: not limited by capacity.
  writeAll(chunk) {
    const p = this.peer;
    if (p === null || p.released) return false;
    p.deliver(chunk);
    return p.backlog() < PIPE_CAPACITY;
  }
  shutdownWrite() { if (this.peer) this.peer.markEof(); }
  poll() {
    let bits = 0;
    if (this.canRead) {
      if (this.queued > 0 || this.eof) bits |= POLL.IN;
      if (this.eof && this.queued === 0) bits |= POLL.HUP;
    }
    if (this.canWrite) {
      const p = this.peer;
      if (p === null || p.released) bits |= POLL.OUT | POLL.ERR;
      else if (p.backlog() < PIPE_CAPACITY) bits |= POLL.OUT;
    }
    return bits;
  }
  nread() { return this.queued; }
  release() {
    this.released = true;
    this.queue = [];
    this.queued = 0;
    this.shutdownWrite();
    if (this.onDrain) this.onDrain();
    this.k.notify();
  }
}
