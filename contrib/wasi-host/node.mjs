// This file is a part of Julia. License is MIT: https://julialang.org/license

// The Node backend of the host: the module's standard streams, sockets,
// child processes, name resolution, signals, terminals, file watching and
// system information. This is the only file that uses Node APIs; a browser
// host provides another object of the same shape.

import fs from 'node:fs';
import net from 'node:net';
import dgram from 'node:dgram';
import dns from 'node:dns';
import os from 'node:os';
import path from 'node:path';
import tty from 'node:tty';
import child_process from 'node:child_process';
import process from 'node:process';

import { E, FT, POLL, KIND, Desc, PipeEnd, errnoOf, byteString, byteText } from './kernel.mjs';
import { FileDesc, seekTo, fileId, byteFileSystem } from './wasi.mjs';

const pathBuffer = (p) => Buffer.from(p, 'latin1');
const guestFS = byteFileSystem(fs, pathBuffer);
const linux = process.platform === 'linux';
const fdPath = (fd) => `/proc/self/fd/${fd}`;
// Linux O_PATH lets a searchable directory serve as cwd without read access.
const searchFlags = (linux ? 0x200000 : fs.constants.O_RDONLY) | fs.constants.O_DIRECTORY;

// Node's process and socket APIs take text. Refuse a byte string if the
// UTF-8 conversion would change it.
function nativeText(bytes) {
  const value = pathBuffer(bytes).toString('utf8');
  return byteText(value) === bytes ? value : null;
}

const HIGH_WATER = 65536;
const WRITE_CAPACITY = 1 << 20;
// Output to a standard stream the host could not write yet (the stream
// would block) is queued up to this many bytes and written from a timer.
const STDIO_QUEUE = 65536;
const STDIO_RETRY_MS = [1, 2, 5, 10, 20, 50];
const PENDING = 1;
const WASI_ID = 65534;
// How long after a child instance exited its control stream may still be
// open (another process holds it) before its status is taken as it is.
const REPORT_GRACE_MS = 1000;

// Signal numbers as the module's libc defines them (Linux's).
export const SIGNALS = [
  null, 'SIGHUP', 'SIGINT', 'SIGQUIT', 'SIGILL', 'SIGTRAP', 'SIGABRT', 'SIGBUS', 'SIGFPE',
  'SIGKILL', 'SIGUSR1', 'SIGSEGV', 'SIGUSR2', 'SIGPIPE', 'SIGALRM', 'SIGTERM', 'SIGSTKFLT',
  'SIGCHLD', 'SIGCONT', 'SIGSTOP', 'SIGTSTP', 'SIGTTIN', 'SIGTTOU', 'SIGURG', 'SIGXCPU',
  'SIGXFSZ', 'SIGVTALRM', 'SIGPROF', 'SIGWINCH', 'SIGIO', 'SIGPWR', 'SIGSYS',
];
const signalNumber = (name) => { const i = SIGNALS.indexOf(name); return i > 0 ? i : 0; };

const u8of = (buf) => new Uint8Array(buf.buffer, buf.byteOffset, buf.length);

const pause = new Int32Array(new SharedArrayBuffer(4));
// Writes u8 from `off` to the non-blocking host descriptor fd, blocking the
// thread while the descriptor would block, as a blocking write does: {off,
// err}, the bytes written and 0 or the errno that ended the write.
function writeWaiting(fd, u8, off = 0) {
  let ms = 0;
  while (off < u8.length) {
    try {
      off += fs.writeSync(fd, u8, off, u8.length - off, null);
      ms = 0;
    } catch (e) {
      if (e.code !== 'EAGAIN') return { off, err: errnoOf(e) };
      ms = Math.min(ms + 1, 10);
      Atomics.wait(pause, 0, 0, ms);
    }
  }
  return { off, err: 0 };
}

const FIFO_READ = fs.constants.O_RDONLY | fs.constants.O_NONBLOCK;
const FIFO_WRITE = fs.constants.O_WRONLY | fs.constants.O_NONBLOCK;

// Only a guest read consumes bytes. In particular, polling and closing one
// of the readers must leave the shared FIFO's unread bytes in the kernel.
class SharedPipeInput extends Desc {
  constructor(kernel, nfd, close) {
    super(KIND.PIPE, FT.STREAM);
    this.k = kernel;
    this.nfd = nfd;
    this.close = close;
    this.canWrite = false;
    this.retry = 0;
    this.timer = null;
    this.eof = false;
    this.error = 0;
  }
  read(u8) {
    try {
      const n = fs.readSync(this.nfd, u8, 0, u8.length, null);
      this.eof = n === 0;
      if (this.timer !== null) clearTimeout(this.timer);
      this.timer = null;
      this.retry = 0;
      return n;
    } catch (e) {
      const err = errnoOf(e);
      if (err === E.AGAIN && this.timer === null) {
        this.retry = Math.min(this.retry + 1, 10);
        this.timer = setTimeout(() => {
          this.timer = null;
          this.k.notify();
        }, this.retry);
      }
      return -err;
    }
  }
  poll(interest = POLL.IN) {
    if (this.eof) return POLL.IN | POLL.HUP;
    return this.timer === null ? interest & POLL.IN : 0;
  }
  drain() { return Promise.resolve(); }
  release() {
    if (this.timer !== null) clearTimeout(this.timer);
    this.close();
  }
}

function sharePipeInput(d) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'wasi-pipe-'));
  const fifo = path.join(dir, 'input');
  const procFds = process.platform === 'linux';
  let rfd, wfd;
  try {
    const result = child_process.spawnSync('mkfifo', [fifo], { stdio: 'ignore' });
    if (result.error) throw result.error;
    if (result.status !== 0) throw Object.assign(new Error('mkfifo failed'), { code: 'EIO' });
    rfd = fs.openSync(fifo, FIFO_READ);
    wfd = fs.openSync(fifo, FIFO_WRITE);
    if (procFds) fs.rmSync(dir, { recursive: true });
  } catch (e) {
    if (rfd !== undefined) fs.closeSync(rfd);
    if (wfd !== undefined) fs.closeSync(wfd);
    fs.rmSync(dir, { recursive: true, force: true });
    throw e;
  }
  const input = new SharedPipeInput(d.k, rfd, () => {
    fs.closeSync(rfd);
    if (!procFds) fs.rmSync(dir, { recursive: true });
  });
  input.open = () => fs.openSync(procFds ? `/proc/self/fd/${rfd}` : fifo, FIFO_READ);
  const queued = new Inbox();
  let retry = 0;
  let timer = null;
  const closeWriter = () => {
    if (wfd === undefined) return;
    fs.closeSync(wfd);
    wfd = undefined;
  };
  const fail = (err) => {
    input.error = err;
    queued.chunks = [];
    queued.size = 0;
    closeWriter();
  };
  const flush = (blocking = false) => {
    let written = 0;
    while (queued.size > 0) {
      const head = queued.chunks[0];
      let n;
      if (blocking) {
        const { off, err } = writeWaiting(wfd, head);
        n = off;
        if (err) {
          fail(err);
          break;
        }
      } else {
        try {
          n = fs.writeSync(wfd, head, 0, head.length, null);
        } catch (e) {
          const err = errnoOf(e);
          if (err === E.AGAIN) {
            retry = Math.min(retry + 1, 10);
            timer = setTimeout(() => { timer = null; flush(); }, retry);
          } else {
            fail(err);
          }
          break;
        }
      }
      retry = 0;
      written += n;
      queued.size -= n;
      if (n === head.length) queued.chunks.shift();
      else queued.chunks[0] = head.subarray(n);
    }
    if (d.eof && queued.size === 0) closeWriter();
    d.notifyDrain();
    return written;
  };
  input.writeBlocking = (chunk) => {
    if (timer !== null) clearTimeout(timer);
    timer = null;
    if (queued.size > 0) flush(true);
    if (input.error) return -input.error;
    const { off, err } = writeWaiting(wfd, chunk);
    if (!err) return off;
    fail(err);
    d.notifyDrain();
    return off || -err;
  };
  d.sharedInput = input;
  d.sink = (chunk) => {
    if (input.error) return -input.error;
    queued.push(chunk);
    if (timer !== null) return chunk.length;
    const n = flush();
    return input.error ? n || -input.error : chunk.length;
  };
  d.sinkBacklog = () => queued.size;
  d.onEof = () => { if (queued.size === 0) closeWriter(); };
  const chunks = d.queue;
  d.queue = [];
  d.queued = 0;
  for (const chunk of chunks) d.sink(chunk);
  if (d.eof) d.onEof();
  return input;
}
const familyOf = (address, fam) => {
  if (fam === 'IPv6' || fam === 6) return 'inet6';
  if (fam === 'IPv4' || fam === 4) return 'inet';
  return net.isIP(address) === 6 ? 'inet6' : 'inet';
};
const anyAddress = (family) => (family === 'inet6' ? '::' : '0.0.0.0');

// A queue of received chunks with a high-water mark on a pausable source.
class Inbox {
  constructor() { this.chunks = []; this.size = 0; }
  push(chunk) { this.chunks.push(chunk); this.size += chunk.length; }
  // Removes and returns everything queued.
  takeAll() {
    const all = Buffer.concat(this.chunks);
    this.chunks = [];
    this.size = 0;
    return all;
  }
  take(u8) {
    let n = 0;
    while (n < u8.length && this.chunks.length > 0) {
      const head = this.chunks[0];
      const m = Math.min(head.length, u8.length - n);
      u8.set(head.subarray(0, m), n);
      n += m;
      if (m === head.length) this.chunks.shift();
      else this.chunks[0] = head.subarray(m);
    }
    this.size -= n;
    return n;
  }
}

// Stops the stream `sock` reading at the host: what it had buffered is
// emitted to its 'data' listeners, and nothing more is read until it is
// resumed. Returns false if the host cannot stop it (bytes it then read
// would not reach another process the descriptor is given to). Node stops
// a stream it is given as a child's stdio itself; a standard stream is
// given by its descriptor number, and this stops it.
function quiesce(sock) {
  sock.pause();
  while (sock.read() !== null);
  const h = sock._handle;
  if (!h || typeof h.readStop !== 'function') return false;
  if (h.reading) {
    h.reading = false;
    if (h.readStop() !== 0) return false;
  }
  return true;
}

// Descriptors 0, 1 and 2: the host's own. Terminals, pipes and sockets are
// read through a stream (so reading never blocks the host); files and other
// devices are read directly. Writes to a terminal, pipe or socket never
// wait: what the stream does not take at once is queued (STDIO_QUEUE bytes
// at most, reported writable while there is room) and retried from a timer.
export class Stdio extends Desc {
  constructor(kernel, nfd, inherited = null) {
    let st = null;
    try { st = fs.fstatSync(nfd); } catch (e) { if (inherited !== null) throw e; }
    const isTTY = tty.isatty(nfd);
    let kind = KIND.UNKNOWN, filetype = FT.UNKNOWN;
    if (isTTY) { kind = KIND.TTY; filetype = FT.CHAR; }
    else if (st?.isFile()) { kind = KIND.FILE; filetype = FT.FILE; }
    else if (st?.isFIFO()) { kind = KIND.PIPE; }
    else if (st?.isSocket()) { kind = KIND.LOCAL; filetype = FT.STREAM; }
    else if (st?.isCharacterDevice()) { kind = KIND.FILE; filetype = FT.CHAR; }
    super(inherited?.kind ?? kind, inherited?.filetype ?? filetype);
    this.k = kernel;
    this.nfd = nfd;
    this.canRead = inherited?.read ?? (nfd === 0);
    this.canWrite = inherited?.write ?? (nfd !== 0);
    this.owned = inherited !== null && nfd > 2;
    this.direct = st === null || (!isTTY && !st.isFIFO() && !st.isSocket());
    this.pos = inherited?.pos ?? null;
    this.stream = null;
    this.inbox = new Inbox();
    this.eof = false;
    this.err = 0;
    this.outq = [];
    this.outSize = 0;
    this.outErr = 0;
    this.retry = 0;
    this.timer = null;
    this.drained = [];
  }
  release() {
    if (this.owned) void this.drain().then(() => fs.closeSync(this.nfd)).catch(() => {});
  }
  startStream() {
    if (this.stream !== null) return;
    const s = this.stream = process.stdin;
    this.listeners = {
      data: (c) => {
        if (this.onData) c = this.onData(c);
        if (c.length === 0) return;
        this.inbox.push(u8of(c));
        if (this.inbox.size >= HIGH_WATER) s.pause();
        this.k.notify();
      },
      end: () => { this.eof = true; this.k.notify(); },
      error: (e) => { this.err = errnoOf(e); this.k.notify(); },
    };
    for (const [ev, f] of Object.entries(this.listeners)) s.on(ev, f);
  }
  // Stops reading the host's stream and cancels queued output.
  detach() {
    if (this.stream !== null) {
      for (const [ev, f] of Object.entries(this.listeners)) this.stream.off(ev, f);
      this.stream.pause();
      this.stream.unref?.();
    }
    if (this.timer !== null) clearTimeout(this.timer);
    this.timer = null;
    this.outq = [];
    this.outSize = 0;
    for (const resolve of this.drained.splice(0)) resolve();
  }
  read(u8) {
    if (!this.canRead) return -E.BADF;
    if (this.direct) {
      try {
        const n = fs.readSync(this.nfd, u8, 0, u8.length, this.pos);
        if (this.pos !== null) this.pos += n;
        return n;
      } catch (e) { return -errnoOf(e); }
    }
    this.startStream();
    if (this.inbox.size > 0) {
      const n = this.inbox.take(u8);
      if (this.inbox.size < HIGH_WATER && this.stream.isPaused()) this.stream.resume();
      return n;
    }
    if (this.err) return -this.err;
    if (this.eof) return 0;
    if (this.stream.isPaused()) this.stream.resume();
    return -E.AGAIN;
  }
  write(u8, all = false) {
    if (!this.canWrite) return -E.BADF;
    if (this.direct) {
      let off = 0;
      while (off < u8.length) {
        try {
          const n = fs.writeSync(this.nfd, u8, off, u8.length - off, this.pos);
          if (n === 0) break;
          off += n;
          if (this.pos !== null) this.pos += n;
        } catch (e) {
          return off > 0 ? off : -errnoOf(e);
        }
      }
      return off;
    }
    // Queued output is written first, as far as the stream takes it now, so
    // that a writer that never waits still sees its reader go away.
    if (this.outSize > 0 && this.timer !== null) this.flush();
    if (this.outErr) {
      const e = this.outErr;
      if (e === E.CONNRESET) this.outErr = E.PIPE;
      return -e;
    }
    let off = 0;
    if (this.outSize === 0) {
      try { off = fs.writeSync(this.nfd, u8, 0, u8.length, null); } catch (e) {
        if (e.code !== 'EAGAIN') return -errnoOf(e);
      }
      if (off === u8.length) return off;
    }
    const m = all ? u8.length - off : Math.min(STDIO_QUEUE - this.outSize, u8.length - off);
    if (m > 0) {
      this.outq.push(u8.slice(off, off + m));
      this.outSize += m;
      this.scheduleFlush();
    }
    return off + m > 0 ? off + m : -E.AGAIN;
  }
  scheduleFlush() {
    if (this.timer !== null) return;
    const ms = STDIO_RETRY_MS[Math.min(this.retry, STDIO_RETRY_MS.length - 1)];
    this.timer = setTimeout(() => { this.timer = null; this.flush(); }, ms);
  }
  flush() {
    while (this.outq.length > 0) {
      const head = this.outq[0];
      let n;
      try { n = fs.writeSync(this.nfd, head, 0, head.length, null); } catch (e) {
        if (e.code === 'EAGAIN') break;
        this.outErr = errnoOf(e);
        this.outq = [];
        this.outSize = 0;
        break;
      }
      this.retry = 0;
      this.outSize -= n;
      if (n === head.length) this.outq.shift();
      else this.outq[0] = head.subarray(n);
    }
    if (this.outq.length > 0) {
      this.retry++;
      this.scheduleFlush();
    } else {
      for (const resolve of this.drained.splice(0)) resolve();
    }
    this.k.notify();
  }
  // Resolves once queued output is written (or failed).
  drain() {
    if (this.outSize === 0) return Promise.resolve();
    return new Promise((resolve) => this.drained.push(resolve));
  }
  seek(offset, whence) {
    if (this.kind !== KIND.FILE || this.filetype !== FT.FILE) return -E.SPIPE;
    let base;
    if (whence === 0) base = 0;
    else if (whence === 2) base = Number(fs.fstatSync(this.nfd).size);
    else if (this.pos !== null) base = this.pos;
    else return -E.SPIPE;
    const p = seekTo(base, offset);
    if (p < 0) return p;
    this.pos = p;
    return 0;
  }
  stat() { return fs.fstatSync(this.nfd, { bigint: true }); }
  poll() {
    let bits = 0;
    if (this.canRead) {
      if (this.direct) bits |= POLL.IN;
      else {
        this.startStream();
        if (this.inbox.size > 0 || this.eof || this.err) bits |= POLL.IN;
        else if (this.stream.isPaused()) this.stream.resume();
        if (this.eof && this.inbox.size === 0) bits |= POLL.HUP;
      }
    }
    if (this.canWrite) {
      if (this.outErr) bits |= POLL.ERR;
      else if (this.outSize < STDIO_QUEUE) bits |= POLL.OUT;
    }
    return bits;
  }
  nread() { return this.inbox.size; }
}

// A regular file a child instance was given: the same open file at the
// host (shared contents and status flags), with its own position, which
// starts where the parent's was. Descriptors 0 to 2 stay open at the host
// after the module closes them.
class InheritedFile extends FileDesc {
  release() { if (this.nfd > 2) super.release(); }
  drain() { return Promise.resolve(); }
}

// A TCP or local stream socket. States: new, bound (a server is listening at
// the host but connections are not accepted yet), listening, connecting,
// failed, connected.
// The name to bind a local socket at the host path `host` by: where the
// host has /proc/self/fd, the socket's directory is held open and named
// through its descriptor, so that the unlink at close (which Node does by
// that name) reaches the directory the socket was made in even if the path
// to it changed since. release() lets the directory go.
function heldName(host) {
  const none = { path: host, release() {} };
  const i = host.lastIndexOf('/');
  const dir = i <= 0 ? '/' : host.slice(0, i);
  let fd;
  try { fd = fs.openSync(dir, fs.constants.O_RDONLY | fs.constants.O_DIRECTORY); } catch { return none; }
  const path = `/proc/self/fd/${fd}/${host.slice(i + 1)}`;
  if (path.length > 107 || !fs.existsSync(`/proc/self/fd/${fd}`)) { fs.closeSync(fd); return none; }
  return { path, release: () => { try { fs.closeSync(fd); } catch {} } };
}

class StreamSocket extends Desc {
  constructor(kernel, family, socket = null, localPath = '') {
    super(family === 'local' ? KIND.LOCAL : KIND.TCP, FT.STREAM);
    this.localPath = localPath;   // a local socket's own name in the module
    this.k = kernel;
    this.family = family;
    this.state = 'new';
    this.server = null;
    this.socket = null;
    this.acceptq = [];
    this.inbox = new Inbox();
    this.eof = false;
    this.err = 0;
    this.soError = 0;
    this.writeEnded = false;
    this.opts = {};
    this.peerPath = '';
    this.shared = false;
    if (socket !== null) this.attach(socket, 'connected');
  }
  attach(sock, state) {
    this.socket = sock;
    this.state = state;
    sock.on('data', (c) => {
      this.inbox.push(u8of(c));
      if (this.inbox.size >= HIGH_WATER) sock.pause();
      this.k.notify();
    });
    sock.on('end', () => { this.eof = true; this.k.notify(); });
    sock.on('error', (e) => {
      if (this.state === 'connecting') { this.soError = errnoOf(e); this.state = 'failed'; }
      else this.err = errnoOf(e);
      this.k.notify();
    });
    sock.on('drain', () => this.k.notify());
    sock.on('close', () => { this.eof = true; this.k.notify(); });
    if (state === 'connecting') {
      sock.on('connect', () => { this.state = 'connected'; this.applyOpts(); this.k.notify(); });
    } else {
      this.applyOpts();
    }
    sock.pause();
  }
  applyOpts() {
    const s = this.socket;
    if (s === null || this.family === 'local') return;
    if (9 in this.opts) s.setNoDelay(this.opts[9] !== 0);
    if (3 in this.opts) s.setKeepAlive(this.opts[3] !== 0, (this.opts[10] ?? 0) * 1000);
  }
  makeServer() {
    const server = net.createServer({ pauseOnConnect: true });
    server.on('connection', (s) => { this.acceptq.push(s); this.k.notify(); });
    return server;
  }
  listenOptions(addr, held) {
    if (this.family === 'local') return { path: held.path };
    return { host: addr.address, port: addr.port, ipv6Only: !!this.opts[14], exclusive: true, backlog: 511 };
  }
  bind(addr, done) {
    if (this.state !== 'new') return -E.INVAL;
    if (addr.family !== this.family) return -E.AFNOSUPPORT;
    const host = this.family === 'local' ? nativeText(addr.host ?? addr.path) : null;
    if (this.family === 'local' && host === null) return -E.ILSEQ;
    const server = this.server = this.makeServer();
    const held = this.family === 'local' ? heldName(host) : null;
    if (held) server.once('close', held.release);
    const onError = (e) => { this.server = null; held?.release(); done(-errnoOf(e)); };
    server.once('error', onError);
    server.once('listening', () => {
      server.off('error', onError);
      server.on('error', () => {});
      this.state = 'bound';
      if (this.family === 'local') this.localPath = addr.path ?? '';
      done(0);
    });
    server.listen(this.listenOptions(addr, held));
    return PENDING;
  }
  listen() {
    if (this.state === 'listening') return 0;
    if (this.state === 'bound') { this.state = 'listening'; this.k.notify(); return 0; }
    if (this.state !== 'new' || this.family === 'local') return -E.INVAL;
    this.server = this.makeServer();
    this.server.on('error', () => {});
    this.server.listen({ host: anyAddress(this.family), port: 0, backlog: 511 });
    this.state = 'listening';
    return 0;
  }
  accept() {
    if (this.state !== 'listening') return -E.INVAL;
    if (this.acceptq.length === 0) return -E.AGAIN;
    return new StreamSocket(this.k, this.family, this.acceptq.shift(), this.localPath);
  }
  connect(addr) {
    if (this.state === 'connecting') return -E.ALREADY;
    if (this.state === 'connected') return -E.ISCONN;
    if (addr.family !== this.family) return -E.AFNOSUPPORT;
    let options;
    if (this.family === 'local') {
      const host = nativeText(addr.host ?? addr.path);
      if (host === null) return -E.ILSEQ;
      options = { path: host };
      this.peerPath = addr.path ?? '';
    } else {
      options = { host: addr.address, port: addr.port, family: this.family === 'inet6' ? 6 : 4 };
      if (this.state === 'bound') {
        const local = this.server.address();
        this.server.close();
        this.server = null;
        options.localAddress = local.address;
        options.localPort = local.port;
      }
    }
    this.attach(net.connect(options), 'connecting');
    return -E.INPROGRESS;
  }
  read(u8) {
    if (!this.canRead) return -E.BADF;
    if (this.inbox.size > 0) {
      const n = this.inbox.take(u8);
      if (this.inbox.size < HIGH_WATER && this.socket.isPaused()) this.socket.resume();
      return n;
    }
    if (this.err) return -this.err;
    if (this.eof) return 0;
    if (this.state === 'connected') {
      this.socket.resume();
      return -E.AGAIN;
    }
    return -E.NOTCONN;
  }
  write(u8, all = false) {
    if (!this.canWrite) return -E.BADF;
    if (this.state !== 'connected') return this.state === 'failed' ? -E.PIPE : -E.NOTCONN;
    // A pipe given by a parent instance is a socket pair at the host; a
    // pipe whose reader is gone fails writes with EPIPE.
    if (this.err) return this.kind === KIND.PIPE && this.err === E.CONNRESET ? -E.PIPE : -this.err;
    if (this.writeEnded || this.socket.destroyed) return -E.PIPE;
    if (!all && this.socket.writableLength >= WRITE_CAPACITY) return -E.AGAIN;
    let off = 0;
    // A pipe from a parent instance is written directly while nothing is
    // queued, so that a writer that never waits sees its reader go away. A
    // blocking write waits here until the pipe takes all of it, unless
    // output of non-blocking writes is still queued ahead of it.
    const fd = this.kind === KIND.PIPE && this.socket.writableLength === 0 ? this.socket._handle?.fd : -1;
    if (Number.isInteger(fd) && fd >= 0 && all) {
      const r = writeWaiting(fd, u8);
      if (r.err === 0) return r.off;
      this.err = r.err;
      if (r.off > 0) return r.off;
      return this.err === E.CONNRESET ? -E.PIPE : -this.err;
    }
    if (Number.isInteger(fd) && fd >= 0) {
      try { off = fs.writeSync(fd, u8, 0, u8.length, null); } catch (e) {
        if (e.code !== 'EAGAIN') {
          this.err = errnoOf(e);
          return this.err === E.CONNRESET ? -E.PIPE : -this.err;
        }
      }
      if (off === u8.length) return off;
    }
    this.socket.write(Buffer.from(u8.subarray(off)));
    return u8.length;
  }
  poll(interest = POLL.IN | POLL.OUT) {
    switch (this.state) {
      case 'listening': return this.acceptq.length > 0 ? POLL.IN : 0;
      case 'failed': return POLL.OUT | POLL.ERR;
      case 'connected': {
        let bits = 0;
        if (this.canRead && (interest & POLL.IN)) {
          if (this.inbox.size > 0 || this.eof || this.err) bits |= POLL.IN;
          else this.socket.resume();
        }
        if (this.err) bits |= POLL.ERR;
        else if (this.canWrite && !this.writeEnded && !this.socket.destroyed && this.socket.writableLength < WRITE_CAPACITY) bits |= POLL.OUT;
        if (this.eof && this.inbox.size === 0 && (this.writeEnded || this.socket.destroyed)) bits |= POLL.HUP;
        return bits;
      }
      default: return 0;
    }
  }
  nread() { return this.inbox.size; }
  shutdown(how) {
    if (this.socket === null || this.state !== 'connected') return -E.NOTCONN;
    if (how & 2) { this.writeEnded = true; this.socket.end(); }
    return 0;
  }
  sockname() {
    if (this.family === 'local') return { family: 'local', path: this.localPath };
    if (this.server !== null) {
      const a = this.server.address();
      if (a) return { family: familyOf(a.address, a.family), address: a.address, port: a.port };
    }
    if (this.socket !== null && this.socket.localAddress) {
      return { family: familyOf(this.socket.localAddress), address: this.socket.localAddress, port: this.socket.localPort };
    }
    return { family: this.family, address: anyAddress(this.family), port: 0 };
  }
  peername() {
    if (this.family === 'local' && this.state === 'connecting') return { family: 'local', path: this.peerPath };
    if (this.socket === null || this.state !== 'connected') return -E.NOTCONN;
    if (this.family === 'local') return { family: 'local', path: this.peerPath };
    if (!this.socket.remoteAddress) return -E.NOTCONN;
    return { family: familyOf(this.socket.remoteAddress), address: this.socket.remoteAddress, port: this.socket.remotePort };
  }
  setopt(opt, value) {
    this.opts[opt] = value;
    if (opt === 9 || opt === 3) this.applyOpts();
    return 0;
  }
  getopt(opt) {
    if (opt === 1) { const v = this.soError; this.soError = 0; return v; }
    if (opt === 7) return 1;
    if (opt === 8) return this.state === 'listening' ? 1 : 0;
    if (opt === 5 || opt === 6) return this.opts[opt] ?? 65536;
    return this.opts[opt] ?? 0;
  }
  drain() {
    const s = this.socket;
    if (s === null || !s.writable || s.writableLength === 0) return Promise.resolve();
    return new Promise((resolve) => s.write(Buffer.alloc(0), resolve));
  }

  // Like a kernel after close(): bytes the socket accepted are still sent,
  // then the connection is shut down; what arrives afterwards is dropped.
  release() {
    const s = this.socket;
    if (s !== null) {
      s.removeAllListeners('data');
      s.on('error', () => {});
      if (this.shared) {
        void this.drain().then(() => s.destroy());
      } else if (this.state === 'connected' && !s.destroyed && !s.writableFinished) {
        s.resume();
        s.once('finish', () => s.destroy());
        s.end();
      } else {
        s.destroy();
      }
    }
    if (this.server !== null) this.server.close();
    for (const s of this.acceptq) s.destroy();
    this.acceptq = [];
  }
}

class DatagramSocket extends Desc {
  constructor(kernel, family) {
    super(KIND.UDP, FT.DGRAM);
    this.k = kernel;
    this.family = family;
    this.sock = null;
    this.msgs = [];
    this.bound = false;
    this.connected = null;
    this.opts = {};
    this.sending = 0;
    this.released = false;
    this.deferred = null;
    this.err = 0;
  }
  ensure() {
    if (this.sock !== null) return this.sock;
    const s = this.sock = dgram.createSocket({
      type: this.family === 'inet6' ? 'udp6' : 'udp4',
      reuseAddr: !!this.opts[2],
      ipv6Only: !!this.opts[14],
    });
    s.on('message', (m, r) => {
      if (this.msgs.length < 1024) this.msgs.push([u8of(m), r]);
      this.k.notify();
    });
    // An error a connected socket reports (from ICMP) is the next receive's.
    s.on('error', (e) => { if (this.connected !== null) this.err = errnoOf(e); this.k.notify(); });
    s.once('listening', () => { this.bound = true; this.applyOpts(); this.k.notify(); });
    return s;
  }
  applyOpts() {
    const s = this.sock;
    if (s === null || !this.bound) return;
    const o = this.opts;
    try {
      if (4 in o) s.setBroadcast(o[4] !== 0);
      if (11 in o) s.setTTL(o[11]);
      if (12 in o) s.setMulticastTTL(o[12]);
      if (13 in o) s.setMulticastLoopback(o[13] !== 0);
      if (5 in o) s.setSendBufferSize(o[5]);
      if (6 in o) s.setRecvBufferSize(o[6]);
      if (this.iface !== undefined) s.setMulticastInterface(this.iface);
    } catch {}
  }
  bind(addr, done) {
    if (this.bound) return -E.INVAL;
    if (addr.family !== this.family) return -E.AFNOSUPPORT;
    const s = this.ensure();
    const onError = (e) => done(-errnoOf(e));
    s.once('error', onError);
    s.bind({ port: addr.port, address: addr.address, exclusive: !this.opts[2] }, () => {
      s.off('error', onError);
      this.bound = true;
      this.applyOpts();
      done(0);
    });
    return PENDING;
  }
  // Node connects a datagram socket asynchronously; what the module does
  // with the socket meanwhile is done in order once it has (deferred). If
  // the connection fails, those are dropped (`drop` is called instead), the
  // socket is not connected, and the next receive reports the error.
  later(f, drop = null) { if (this.deferred !== null) this.deferred.push([f, drop]); else f(); }
  connect(addr) {
    const s = this.ensure();
    if (addr.family === null) {
      if (this.connected === null) return -E.NOTCONN;
      this.connected = null;
      this.later(() => { try { s.disconnect(); } catch {} });
      return 0;
    }
    if (this.connected !== null) return -E.ISCONN;
    this.connected = addr;
    this.err = 0;
    this.later(() => {
      this.deferred = [];
      s.connect(addr.port, addr.address, (err) => {
        const q = this.deferred;
        this.deferred = null;
        if (err) {
          if (this.connected === addr) this.connected = null;
          this.err = errnoOf(err);
          for (const [, drop] of q) drop?.();
          this.k.notify();
          return;
        }
        for (let i = 0; i < q.length; i++) {
          q[i][0]();
          if (this.deferred !== null) { this.deferred.push(...q.slice(i + 1)); return; }
        }
      });
    });
    return 0;
  }
  sendto(addr, data) {
    const s = this.ensure();
    const buf = Buffer.from(data);
    if (buf.length > (this.family === 'inet6' ? 65527 : 65507)) return -E.MSGSIZE;
    // A datagram handed over is sent even if the socket is closed next.
    const sent = () => { if (--this.sending === 0 && this.released) this.close(); };
    try {
      if (addr.family === null) {
        if (this.connected === null) return -E.DESTADDRREQ;
        this.sending++;
        this.later(() => s.send(buf, sent), sent);
      } else {
        if (this.connected !== null) return -E.ISCONN;
        this.sending++;
        this.later(() => s.send(buf, addr.port, addr.address, sent), sent);
      }
    } catch (e) {
      this.sending--;
      return -errnoOf(e);
    }
    return buf.length;
  }
  recvfrom(u8) {
    if (this.msgs.length === 0 && this.err) { const e = this.err; this.err = 0; return -e; }
    if (this.msgs.length === 0) return -E.AGAIN;
    const [m, r] = this.msgs.shift();
    const n = Math.min(m.length, u8.length);
    u8.set(m.subarray(0, n));
    return { count: n, truncated: m.length > u8.length,
             addr: { family: familyOf(r.address, r.family), address: r.address, port: r.port } };
  }
  read(u8) { const r = this.recvfrom(u8); return typeof r === 'number' ? r : r.count; }
  write(u8) { return this.sendto({ family: null }, u8); }
  poll() { return (this.msgs.length > 0 || this.err ? POLL.IN : 0) | POLL.OUT; }
  nread() { return this.msgs.length > 0 ? this.msgs[0][0].length : 0; }
  shutdown() { return -E.NOTCONN; }
  sockname() {
    try {
      const a = this.sock.address();
      return { family: familyOf(a.address, a.family), address: a.address, port: a.port };
    } catch { return { family: this.family, address: anyAddress(this.family), port: 0 }; }
  }
  peername() {
    if (this.connected === null) return -E.NOTCONN;
    if (this.deferred !== null) return { family: this.connected.family, address: this.connected.address, port: this.connected.port };
    try {
      const a = this.sock.remoteAddress();
      return { family: familyOf(a.address, a.family), address: a.address, port: a.port };
    } catch { return -E.NOTCONN; }
  }
  setopt(opt, value) { this.opts[opt] = value; this.applyOpts(); return 0; }
  // Multicast membership (op 1 join, 2 leave, 3 join for a source, 4 leave
  // for a source) or the sending interface (5, kept until the socket is
  // bound). iface: an IPv4 address, or an IPv6 interface index in scope_id.
  mcast(op, group, source, iface) {
    if (!this.bound && op !== 5) return -E.BADF;
    let name;
    if (this.family === 'inet') {
      if (iface.family === 'inet') name = iface.address;
    } else if (iface.scope_id) {
      const e = interfaces().find((x) => x.index === iface.scope_id);
      if (!e) return -E.NODEV;
      name = `::%${e.name}`;
    }
    const s = this.sock;
    if (op === 5 && !this.bound) { this.iface = name ?? anyAddress(this.family); return 0; }
    try {
      switch (op) {
        case 1: s.addMembership(group.address, name); break;
        case 2: s.dropMembership(group.address, name); break;
        case 3: s.addSourceSpecificMembership(source.address, group.address, name); break;
        case 4: s.dropSourceSpecificMembership(source.address, group.address, name); break;
        case 5: s.setMulticastInterface(name ?? anyAddress(this.family)); break;
        default: return -E.INVAL;
      }
    } catch (e) { return -errnoOf(e); }
    return 0;
  }
  getopt(opt) {
    if (opt === 7) return 2;
    if (opt === 1) return 0;
    if ((opt === 5 || opt === 6) && this.bound) {
      try { return opt === 5 ? this.sock.getSendBufferSize() : this.sock.getRecvBufferSize(); } catch {}
    }
    return this.opts[opt] ?? (opt === 5 || opt === 6 ? 212992 : 0);
  }
  close() { if (this.sock !== null) try { this.sock.close(); } catch {} }
  release() {
    this.released = true;
    this.msgs = [];
    if (this.sending === 0) this.close();
  }
}

const SERVICES = {
  echo: 7, discard: 9, daytime: 13, ftp: 21, ssh: 22, telnet: 23, smtp: 25,
  domain: 53, http: 80, pop3: 110, ntp: 123, imap: 143, https: 443,
};

// Wire values of name resolution (wasi-host.h).
const EAI = { NONAME: -1001, AGAIN: -1002, FAIL: -1003, FAMILY: -1004, SERVICE: -1005, NODATA: -1006 };
const AI = { PASSIVE: 1, CANONNAME: 2, NUMERICHOST: 4, V4MAPPED: 8, ALL: 16, ADDRCONFIG: 32, NUMERICSERV: 64 };
const NI = { NUMERICHOST: 1, NUMERICSERV: 2, NOFQDN: 4, NAMEREQD: 8, DGRAM: 16 };
const SOCK = { STREAM: 1, DGRAM: 2 };

function dnsError(e) {
  switch (e?.code) {
    case 'ENOTFOUND': case 'ENONAME': return EAI.NONAME;
    case 'EAI_AGAIN': case 'ETIMEOUT': return EAI.AGAIN;
    case 'ENODATA': return EAI.NODATA;
    case 'EAI_FAMILY': return EAI.FAMILY;
    default: return EAI.FAIL;
  }
}

// The host's network interfaces, one entry per address: {name, index,
// internal, mac (bytes), family, address, netmask, scopeid}. Linux gives
// the interface index in sysfs; elsewhere interfaces are numbered in order.
function interfaces() {
  const out = [];
  let order = 0;
  for (const [name, addrs] of Object.entries(os.networkInterfaces())) {
    order++;
    let index = order;
    try { index = Number(fs.readFileSync(`/sys/class/net/${name}/ifindex`, 'utf8')) || order; } catch {}
    for (const a of addrs) {
      out.push({
        name, index, internal: a.internal,
        mac: a.mac.split(':').map((h) => parseInt(h, 16)),
        family: familyOf(a.address, a.family), address: a.address, netmask: a.netmask,
        scopeid: a.scopeid ?? 0,
      });
    }
  }
  return out;
}

export function nodeSystem({ self = null, held = [], emptyStdin = false } = {}) {
  const signalListeners = new Map();
  const stdios = [];
  const inherited = [];
  // Host descriptors above 2 this process was started with: they are not
  // close-on-exec, so every process it starts would inherit them.
  const adopted = new Set(held);
  const children = new Set();
  // pid -> child, from its start until it exits: a signal to the child
  // goes through its process handle, so never to a reused pid.
  const live = new Map();
  // pids of children that exited and whose status has not been reported
  // yet: a signal to one is accepted and delivers nothing, as to a zombie.
  const zombies = new Set();
  // Process ids of the instances this one descends from (their hosts'
  // processes), nearest last: a signal to one is sent to that instance
  // over the control streams, never to the process.
  const ancestors = self?.ancestors ?? [];
  // Sends signal signum to `child`: 0 or -errno. A child instance's signals
  // wait until its host says it is ready (its signal listeners are in
  // place), and are dropped if it exits first.
  const signalChild = (child, signum) => {
    if (signum === 0) return 0;
    if (child.held) { child.held.push(signum); return 0; }
    let err = 0;
    const onError = (e) => { err = errnoOf(e); };
    child.on('error', onError);
    try {
      if (child.kill(SIGNALS[signum])) return 0;
      return -(err || E.SRCH);
    } catch (e) {
      return -errnoOf(e);
    } finally {
      child.off('error', onError);
    }
  };
  const pipeReaders = new WeakMap();
  const sleeper = new Int32Array(new SharedArrayBuffer(4));
  let raw = false;
  const sys = {
    fs: guestFS,
    openSearchDirectory(path) {
      const fd = guestFS.openSync(path, searchFlags);
      try {
        guestFS.accessSync(linux ? fdPath(fd) + '/.' : path, fs.constants.X_OK);
        return fd;
      } catch (e) {
        fs.closeSync(fd);
        throw e;
      }
    },
    directoryPath(fd, parent, knownPath) {
      if (!linux)
        return knownPath === undefined ? null
          : byteString(fs.realpathSync.native(pathBuffer(knownPath), { encoding: 'buffer' }));
      if (!parent) return byteString(fs.readlinkSync(fdPath(fd), { encoding: 'buffer' }));
      const ancestor = fs.openSync(fdPath(fd) + '/..', searchFlags);
      try { return byteString(fs.readlinkSync(fdPath(ancestor), { encoding: 'buffer' })); }
      finally { fs.closeSync(ancestor); }
    },
    openDirectoryFd: linux ? (fd, flags) => fs.openSync(fdPath(fd) + '/.', flags) : null,
    monotonicNs: () => process.hrtime.bigint(),
    cpuNs: () => { const u = process.cpuUsage(); return BigInt(u.user + u.system) * 1000n; },
    now: () => performance.now(),
    setTimeout, clearTimeout, setImmediate, clearImmediate,
    // Blocks the host's thread for ms milliseconds.
    sleepSync: (ms) => { Atomics.wait(sleeper, 0, 0, ms); },
    identity: () => ({ uid: process.getuid?.() ?? 0, gid: process.getgid?.() ?? 0 }),
    interfaces,
    // Called when the terminal's interrupt character arrives in raw mode;
    // returns whether it took it as an interrupt (the character is then
    // not input).
    onInterruptChar: null,
    // Calls f on SIGINT while armed; disarmed, SIGINT has the action it
    // would have without this host's listener (by default, termination).
    interruptSource(f) {
      let armed = false;
      return {
        arm() { if (!armed) { process.on('SIGINT', f); armed = true; } },
        disarm() { if (armed) { process.off('SIGINT', f); armed = false; } },
      };
    },
    stdio: (kernel, nfd) => {
      if (nfd === 0 && emptyStdin) {
        const d = new Stdio(kernel, fs.openSync(os.devNull, 'r'), { read: true, write: false });
        d.owned = true;
        return d;
      }
      const d = new Stdio(kernel, nfd);
      if (nfd === 0) {
        d.onData = (c) => {
          if (!raw || !c.includes(3) || !sys.onInterruptChar || !sys.onInterruptChar()) return c;
          return c.filter((b) => b !== 3);
        };
      }
      stdios.push(d);
      return d;
    },
    inherit: (kernel, nfd, info) => {
      if (nfd > 2) adopted.add(nfd);
      let d;
      if (info.sharedPipe) {
        const socket = new net.Socket({ fd: nfd, readable: true, writable: false, pauseOnCreate: true });
        d = new SharedPipeInput(kernel, nfd, () => {
          socket.destroy();
          // Libuv leaves host standard descriptors open when closing a handle.
          if (nfd <= 2) fs.closeSync(nfd);
        });
        d.open = () => fs.openSync(`/proc/self/fd/${nfd}`, FIFO_READ);
      } else if (info.kind === KIND.PIPE || info.kind === KIND.TCP || info.kind === KIND.LOCAL) {
        const socket = new net.Socket({
          fd: nfd, readable: info.read, writable: info.write, allowHalfOpen: true, pauseOnCreate: true,
        });
        d = new StreamSocket(kernel, info.family ?? 'local', socket, info.localPath);
        d.kind = info.kind;
        d.filetype = info.filetype;
        d.peerPath = info.peerPath ?? '';
        d.canRead = info.read;
        d.canWrite = info.write;
        d.shared = true;
      } else if (info.file) {
        d = new InheritedFile({ fs }, nfd, '', FT.FILE, '/', fileId(fs.fstatSync(nfd, { bigint: true })));
        d.canRead = info.read;
        d.canWrite = info.write;
        d.pos = info.pos ?? 0;
        d.append = info.append;
        d.nativeAppend = info.nativeAppend;
        inherited.push(d);
        return d;
      } else {
        d = new Stdio(kernel, nfd, info);
      }
      if (typeof info.ahead === 'string') d.inbox.push(u8of(Buffer.from(info.ahead, 'base64')));
      inherited.push(d);
      return d;
    },
    drainOutput: () => Promise.all([...stdios, ...inherited].map((d) => d.drain())),
    // The host directory `path` as a directory descriptor whose paths
    // cannot leave it.
    preopen: (kernel, path) => {
      const real = fs.realpathSync.native(path, { encoding: 'buffer' });
      const root = byteString(real);
      const nfd = fs.openSync(real, fs.constants.O_RDONLY | fs.constants.O_DIRECTORY);
      const d = new FileDesc(sys, nfd, root, FT.DIR, root, fileId(fs.fstatSync(nfd, { bigint: true })));
      d.canWrite = false;
      return d;
    },

    socket(kernel, family, type) {
      if (type === SOCK.STREAM) return new StreamSocket(kernel, family);
      if (type === SOCK.DGRAM && family !== 'local') return new DatagramSocket(kernel, family);
      return -E.PROTONOSUPPORT;
    },

    // Starts a child. `stdio[i]` is null (ignore) or a descriptor. Calls
    // started(status, pid) once, then exited(code, signum) if it started.
    spawn(kernel, req, started, exited) {
      const fail = (status) => queueMicrotask(() => started(status, 0));
      const own = self !== null && req.file === byteText(self.command);
      if (!own && self?.only) return fail(-E.NOSYS);
      if (req.cwdFd !== null && (own || !linux)) return fail(-E.NOENT);
      const file = own ? process.execPath : nativeText(req.file);
      const argv = own ? [] : req.argv.map(nativeText);
      const variables = own || req.env === null ? null : req.env.map(nativeText);
      const cwd = req.cwdFd === null ? nativeText(req.cwd) : `/proc/${process.pid}/fd/${req.cwdFd}`;
      if (file === null || argv.includes(null) || variables?.includes(null) ||
          (cwd === null && !linux)) return fail(-E.ILSEQ);
      if (own && [req.uid, req.gid].some((id) => id !== null && id !== WASI_ID))
        return fail(-E.PERM);
      const stdio = [];
      const mapping = [];
      const sockets = new Set();
      const inputs = new Map();
      // A descriptor the child reads that the host reads through a stream:
      // the stream is stopped. What the host had read ahead and the module
      // had not read yet goes first to a child instance; a native child
      // cannot be given it, so a socket with such bytes is refused (EBUSY)
      // and a standard stream's stay with this module.
      const readAhead = [];
      for (const [fd, d] of req.stdio.entries()) {
        if (d === null) {
          stdio.push('ignore');
          mapping.push(null);
          continue;
        }
        let target;
        const stream = d instanceof StreamSocket ? d.socket : d instanceof Stdio ? d.stream : null;
        const read = d.canRead && (fd === 0 || fd > 2);
        const sharedPipe = read && d.kind === KIND.PIPE && (d instanceof PipeEnd || d instanceof SharedPipeInput);
        if (sharedPipe) {
          inputs.set(fd, d);
          target = 'pipe';
        } else if (d instanceof PipeEnd) target = 'pipe';
        else if (typeof d.nfd === 'number') target = d.nfd;
        else if (d instanceof StreamSocket && d.state === 'connected' && !d.socket.destroyed) {
          target = d.socket;
          sockets.add(d);
        } else return fail(-E.NOTSUP);
        if (read && stream !== null) {
          if (!quiesce(stream)) return fail(-E.BUSY);
          if (!own && d instanceof StreamSocket && d.inbox.size > 0) return fail(-E.BUSY);
          readAhead[fd] = d;
        }
        stdio.push(target);
        const file = d instanceof FileDesc && d.filetype === FT.FILE;
        mapping.push({
          kind: d.kind, filetype: d.filetype, family: d.family, localPath: d.localPath, peerPath: d.peerPath,
          read, write: d.canWrite && fd !== 0,
          pos: file || (fd > 2 && !d.append) ? d.pos : undefined,
          file, append: !!d.append, nativeAppend: !!d.nativeAppend, sharedPipe,
        });
      }
      // A descriptor this process was started with and the module does not
      // give the child is replaced by /dev/null at the same number in the
      // child, so the child does not hold it open.
      let blank = null;
      for (const nfd of adopted) {
        while (stdio.length <= nfd) {
          stdio.push('ignore');
          mapping.push(null);
        }
        if (stdio[nfd] !== 'ignore') continue;
        if (blank === null) {
          try { blank = fs.openSync('/dev/null', 'r'); } catch (e) { return fail(-errnoOf(e)); }
        }
        stdio[nfd] = blank;
      }
      // Another instance starts natively with the host's own environment;
      // the module's environment reaches it through the control stream.
      const control = own ? stdio.length : -1;
      if (own) stdio.push('pipe');
      const env = variables === null ? process.env : Object.fromEntries(variables.map((kv) => {
        const i = kv.indexOf('=');
        return i < 0 ? [kv, ''] : [kv.slice(0, i), kv.slice(i + 1)];
      }));
      const options = {
        argv0: own ? file : argv[0] ?? file, cwd, env, stdio,
        detached: req.detached, windowsHide: req.hide, windowsVerbatimArguments: req.verbatim,
      };
      if (!own && req.uid !== null) options.uid = req.uid;
      if (!own && req.gid !== null) options.gid = req.gid;
      let child;
      let report = null;
      let spawned = false;
      let announced = false;
      let controlSent = true;
      const announce = () => {
        if (spawned && controlSent && !announced) {
          announced = true;
          started(0, child.pid);
        }
      };
      const inputFds = [];
      try {
        for (const [i, d] of inputs) {
          const input = d instanceof PipeEnd ? d.sharedInput ?? sharePipeInput(d) : d;
          stdio[i] = input.open();
          inputFds.push(stdio[i]);
        }
        if (cwd === null) {
          const fd = fs.openSync(pathBuffer(req.cwd), searchFlags);
          inputFds.push(fd);
          options.cwd = `/proc/${process.pid}/fd/${fd}`;
        }
        child = child_process.spawn(file, own ? self.arguments(control, []) : argv.slice(1), options);
      } catch (e) {
        return fail(-errnoOf(e));
      } finally {
        for (const fd of inputFds) fs.closeSync(fd);
        if (blank !== null) fs.closeSync(blank);
      }
      if (own && child.pid !== undefined && child.stdio[control]) {
        readAhead.forEach((d, fd) => {
          if (d.inbox.size > 0) mapping[fd].ahead = d.inbox.takeAll().toString('base64');
        });
        const c = child.stdio[control];
        c.on('error', () => {});
        // A blocking parent write may start as soon as spawn returns.
        // The child's startup record must already have reached EOF.
        controlSent = inputs.size === 0;
        c.end(JSON.stringify({
          fds: mapping, args: req.argv.slice(1),
          env: req.env ?? Object.entries(process.env).map(([k, v]) => byteText(`${k}=${v}`)),
          ancestors: [...ancestors, process.pid],
        }), () => {
          controlSent = true;
          announce();
        });
        child.held = [];
        // The child's host writes lines: "ready" once its signal listeners
        // are in place, "kill PID N" for signal N to the instance whose
        // host is PID (this one or an ancestor), and "signal N" when the
        // default action of signal N ended it.
        report = new Promise((resolve) => {
          let text = '';
          let ended = 0;
          const line = (l) => {
            let m;
            if (l === 'ready') {
              const held = child.held ?? [];
              child.held = null;
              if (live.has(child.pid)) for (const n of held) signalChild(child, n);
            } else if ((m = /^kill (\d+) (\d+)$/.exec(l))) {
              const pid = Number(m[1]), n = Number(m[2]);
              if (!(n >= 1 && n <= 31)) return;
              if (pid === process.pid) kernel.receive(n);
              else if (ancestors.includes(pid)) self.signalAncestor(pid, n);
            } else if ((m = /^signal (\d+)$/.exec(l))) {
              ended = Number(m[1]);
            }
          };
          c.setEncoding('utf8');
          c.on('data', (t) => {
            text += t;
            let i;
            while ((i = text.indexOf('\n')) >= 0) {
              line(text.slice(0, i));
              text = text.slice(i + 1);
            }
          });
          c.once('close', () => { if (text !== '') line(text); resolve(ended); });
        });
      }
      if (child.pid !== undefined)
        for (const d of sockets) d.shared = true;
      child.detachedChild = req.detached;
      children.add(child);
      child.once('spawn', () => { spawned = true; live.set(child.pid, child); announce(); });
      child.once('error', (e) => { children.delete(child); if (!spawned) started(-errnoOf(e), 0); });
      child.once('exit', (code, signal) => {
        children.delete(child);
        child.held = null;
        if (!spawned) return;
        controlSent = true;
        announce();
        const pid = child.pid;
        live.delete(pid);
        zombies.add(pid);
        let reported = false;
        const status = (c, n) => {
          if (reported) return;
          reported = true;
          zombies.delete(pid);
          exited(c, n);
        };
        // A signal the module has no number for still reads as a failure.
        const raw = () => {
          if (!signal) return status(code ?? 0, 0);
          const n = signalNumber(signal);
          status(n ? 0 : 128 + (os.constants.signals[signal] ?? 0), n);
        };
        if (report === null) return raw();
        // Another instance that a signal ended (its default action, taken
        // in that instance) says so on its control stream before it exits;
        // the stream closes when it has exited.
        const late = setTimeout(raw, REPORT_GRACE_MS);
        void report.then((n) => {
          clearTimeout(late);
          if (n >= 1 && n <= 31 && code === 128 + n) status(0, n);
          else raw();
        });
      });
      req.stdio.forEach((d, i) => {
        if (!(d instanceof PipeEnd)) return;
        const s = child.stdio[i];
        if (!s) return;
        kernel.ref(d);
        let open = 0;
        const done = () => { if (--open === 0) kernel.unref(d); };
        s.on('error', () => {});
        const forwardsInput = d.canRead && (i === 0 || i > 2) && s.writable;
        if (forwardsInput) {
          open++;
          let readers = pipeReaders.get(d);
          if (!readers) {
            readers = new Set();
            pipeReaders.set(d, readers);
            const leastBacklog = () => {
              let target;
              for (const stream of readers)
                if (stream.writable && (!target || stream.writableLength < target.writableLength)) target = stream;
              return target;
            };
            // Like a pipe read by several processes: the reader that took
            // the last bytes takes the next while it keeps up.
            let current;
            d.sink = (chunk) => {
              if (!(current && readers.has(current) && current.writable && current.writableLength < HIGH_WATER))
                current = leastBacklog();
              const target = current;
              if (target) target.write(Buffer.from(chunk), (err) => {
                if (err) target.destroy();
                d.notifyDrain();
              });
            };
            d.sinkBacklog = () => leastBacklog()?.writableLength ?? Infinity;
            d.onEof = () => { for (const stream of readers) stream.end(); };
          }
          readers.add(s);
          const chunks = d.queue;
          d.queue = [];
          d.queued = 0;
          for (const c of chunks) d.sink(c);
          if (d.eof) s.end();
          d.notifyDrain();
          s.once('close', () => {
            readers.delete(s);
            if (readers.size === 0) {
              pipeReaders.delete(d);
              d.sink = null;
              d.sinkBacklog = () => 0;
              d.onEof = null;
            }
            done();
            if (!d.released) d.notifyDrain();
          });
        }
        if (d.canWrite && i !== 0 && s.readable) {
          open++;
          const reader = d.peer;
          // Once nothing reads the pipe, the child's stream is closed here
          // (after what is still owed to it when it also reads through it),
          // so that its next write fails. The stream is a socket pair: if
          // bytes it sent were still unread, that write fails with
          // ECONNRESET and the one after with EPIPE (and SIGPIPE).
          const breakPipe = () => {
            if (s.destroyed) return;
            if (!forwardsInput || s.writableLength === 0) s.destroy();
            else { s.once('finish', () => s.destroy()); if (!s.writableEnded) s.end(); }
          };
          const resume = () => {
            if (s.destroyed) return;
            if (d.broken()) breakPipe();
            else if (s.isPaused()) s.resume();
          };
          if (d.broken()) breakPipe();
          else reader.drainListeners.add(resume);
          s.on('data', (c) => {
            const room = d.writeAll(u8of(c));
            if (room === null) breakPipe();
            else if (!room) s.pause();
          });
          // A one-way pipe gets EOF when its last writer releases it.
          if (forwardsInput) s.on('end', () => d.shutdownWrite());
          s.once('close', () => {
            reader?.drainListeners.delete(resume);
            done();
          });
        }
        if (open === 0) kernel.unref(d);
      });
    },

    // Signals another process: never this host's own process or a group.
    // A child is signalled through its handle; an ancestor instance through
    // the control streams. Any other process only when `foreign`.
    kill(pid, signum, foreign) {
      if (pid <= 0 || pid === process.pid) return -E.PERM;
      const name = signum === 0 ? 0 : SIGNALS[signum];
      if (name !== 0 && !Object.hasOwn(os.constants.signals, name)) return -E.INVAL;
      const child = live.get(pid);
      if (child) return signalChild(child, signum);
      if (zombies.has(pid)) return 0;
      if (!foreign) return -E.PERM;
      if (ancestors.includes(pid)) {
        if (signum === 0) return 0;
        return self.signalAncestor(pid, signum) ? 0 : -E.SRCH;
      }
      try { process.kill(pid, name); return 0; } catch (e) { return -errnoOf(e); }
    },

    // Calls back with {canon, entries: [{socktype, addr}]} or a wire EAI code.
    getaddrinfo({ node, service, flags, family, socktype }, cb) {
      let port = 0;
      if (service !== null && service !== '') {
        if (/^\d+$/.test(service)) port = Number(service);
        else if (flags & AI.NUMERICSERV) return cb(EAI.NONAME);
        else if (service in SERVICES) port = SERVICES[service];
        else return cb(EAI.SERVICE);
        if (port > 65535) return cb(EAI.SERVICE);
      }
      const types = socktype ? [socktype] : [SOCK.STREAM, SOCK.DGRAM];
      const fam = family === 1 ? 4 : family === 2 ? 6 : 0;
      const finish = (addrs) => {
        const entries = [];
        for (const a of addrs) {
          const f = net.isIP(a) === 6 ? 'inet6' : 'inet';
          for (const t of types) entries.push({ socktype: t, addr: { family: f, address: a, port } });
        }
        if (entries.length === 0) return cb(EAI.NONAME);
        cb({ canon: (flags & AI.CANONNAME) && node ? node : '', entries });
      };
      if (node === null || node === '') {
        const both = (flags & AI.PASSIVE) ? ['0.0.0.0', '::'] : ['127.0.0.1', '::1'];
        return finish(both.filter((a) => fam === 0 || net.isIP(a) === fam));
      }
      const ip = net.isIP(node);
      if (ip !== 0) {
        if (fam !== 0 && fam !== ip) {
          if (fam === 6 && ip === 4 && (flags & AI.V4MAPPED)) return finish([`::ffff:${node}`]);
          return cb(EAI.NONAME);
        }
        return finish([node]);
      }
      if (flags & AI.NUMERICHOST) return cb(EAI.NONAME);
      let hints = 0;
      if (flags & AI.ADDRCONFIG) hints |= dns.ADDRCONFIG;
      if (fam === 6 && (flags & AI.V4MAPPED)) hints |= dns.V4MAPPED;
      if (fam === 6 && (flags & AI.ALL)) hints |= dns.ALL;
      dns.lookup(node, { all: true, family: fam, hints, order: 'verbatim' }, (err, list) => {
        if (err) return cb(dnsError(err));
        finish(list.map((x) => x.address));
      });
    },

    // Calls back with {host, service} or a wire EAI code.
    getnameinfo({ addr, flags }, cb) {
      const numericHost = addr.address;
      const numericServ = String(addr.port);
      if ((flags & NI.NUMERICHOST) && (flags & NI.NUMERICSERV)) {
        return queueMicrotask(() => cb({ host: numericHost, service: numericServ }));
      }
      dns.lookupService(addr.address, addr.port, (err, host, service) => {
        if (err) {
          if (flags & NI.NAMEREQD) return cb(EAI.NONAME);
          return cb({ host: numericHost, service: numericServ });
        }
        if (flags & NI.NUMERICHOST) host = numericHost;
        if (flags & NI.NUMERICSERV) service = numericServ;
        if (flags & NI.NOFQDN) host = host.split('.')[0];
        cb({ host, service });
      });
    },

    signal(signum, on, deliver) {
      const name = SIGNALS[signum];
      if (!name || name === 'SIGKILL' || name === 'SIGSTOP') return -E.INVAL;
      if (on) {
        if (signalListeners.has(signum)) return 0;
        const f = () => deliver(signum);
        try { process.on(name, f); } catch (e) { return -errnoOf(e); }
        signalListeners.set(signum, f);
      } else {
        const f = signalListeners.get(signum);
        if (f) process.off(name, f);
        signalListeners.delete(signum);
      }
      return 0;
    },

    ttyMode(desc, mode) {
      if (!(desc instanceof Stdio) || desc.kind !== KIND.TTY) return -E.NOTTY;
      if (!process.stdin.isTTY) return -E.NOTTY;
      process.stdin.setRawMode(mode !== 0);
      raw = mode !== 0;
      // In raw mode the interrupt character arrives as input: watch for it.
      if (raw) stdios.find((d) => d.nfd === 0)?.startStream();
      return 0;
    },
    ttySize(desc) {
      if (!(desc instanceof Stdio) || desc.kind !== KIND.TTY) return -E.NOTTY;
      const order = desc.nfd === 2 ? [2, 1] : [1, 2];
      for (const n of order) {
        const s = n === 1 ? process.stdout : process.stderr;
        if (tty.isatty(n) && s.isTTY) {
          const [cols, rows] = s.getWindowSize();
          return { cols, rows };
        }
      }
      return -E.NOTTY;
    },
    resetTerminal() {
      if (process.stdin.isTTY && process.stdin.isRaw) process.stdin.setRawMode(false);
      raw = false;
    },

    // Releases what the module left at the host: signal listeners, the
    // standard streams' readers and queues, and its children: a child
    // started detached keeps running, the others are killed (SIGKILL).
    // Restores the terminal.
    dispose() {
      for (const [signum, f] of signalListeners) process.off(SIGNALS[signum], f);
      signalListeners.clear();
      for (const d of stdios) d.detach();
      for (const d of inherited) if (d instanceof Stdio) d.detach();
      inherited.length = 0;
      for (const child of children) {
        if (!child.detachedChild) { try { child.kill('SIGKILL'); } catch {} }
        for (const st of child.stdio) st?.destroy();
        child.unref();
      }
      children.clear();
      live.clear();
      zombies.clear();
      sys.resetTerminal();
    },

    watch(path, recursive, cb) {
      try {
        const name = recursive ? nativeText(path) : pathBuffer(path);
        if (name === null) return -E.ILSEQ;
        const w = fs.watch(name, { recursive, persistent: true, encoding: 'buffer' }, (type, name) => {
          if (recursive && !name?.length) cb(-E.ILSEQ, 0, null);
          else {
            const bytes = typeof name === 'string' ? Buffer.from(name) : name;
            cb(0, type === 'rename' ? 1 : 2, bytes ? u8of(bytes) : null);
          }
        });
        w.on('error', (e) => cb(-errnoOf(e), 0, null));
        return w;
      } catch (e) { return -errnoOf(e); }
    },

    sysinfo(is64) {
      const total = os.totalmem();
      return {
        pid: process.pid, ppid: process.ppid, ncpu: os.availableParallelism(), pageSize: 65536,
        total, free: os.freemem(),
        constrained: is64 ? 16 * 2 ** 30 : 4 * 2 ** 30,
        rss: process.memoryUsage.rss(), uptimeMs: Math.round(os.uptime() * 1000),
        loadavg: os.loadavg(), hostname: os.hostname(),
      };
    },
  };
  return sys;
}
