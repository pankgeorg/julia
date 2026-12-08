// This file is a part of Julia. License is MIT: https://julialang.org/license

// The web platform backend of the host: the same services as node.mjs, from
// what a page or a dedicated worker has. Files are a MemFS (memfs.mjs); the
// standard streams and the terminal are byte channels the embedder connects
// (a terminal emulation, a log); there are no sockets, name resolution of
// names, child processes or host signals. Uses only ECMAScript, WebAssembly
// and web platform globals.
//
// What the module sees where a service does not exist:
//   socket            ENOSYS, for every family and type
//   getaddrinfo       numeric addresses and "localhost" resolve; any other
//                     name fails with EAI_FAIL
//   getnameinfo       numeric answers; NI_NAMEREQD fails with EAI_NONAME
//   spawn             ENOSYS
//   kill              signal 0 or a signal the module listens for, to its
//                     own pid; ESRCH otherwise
//   watch             ENOSYS
//   cpuNs             the monotonic clock (no CPU time on the web platform)
//   sleepSync         only where Atomics.wait may block (a worker with
//                     SharedArrayBuffer, i.e. cross-origin isolated)

import { E, FT, POLL, KIND, Desc } from './kernel.mjs';
import { FileDesc, fileId } from './wasi.mjs';

const S_IFCHR = 0o020000, S_IFIFO = 0o010000;
const EAI = { NONAME: -1001, AGAIN: -1002, FAIL: -1003, FAMILY: -1004, SERVICE: -1005, NODATA: -1006 };
const AI = { PASSIVE: 1, CANONNAME: 2, NUMERICHOST: 4, V4MAPPED: 8, ALL: 16, ADDRCONFIG: 32, NUMERICSERV: 64 };
const NI = { NUMERICHOST: 1, NUMERICSERV: 2, NOFQDN: 4, NAMEREQD: 8, DGRAM: 16 };
const SOCK = { STREAM: 1, DGRAM: 2 };
const SIGINT = 2, SIGWINCH = 28;
// Output the embedder has not taken is kept up to this many bytes; a write
// beyond it is still taken (a write in blocking mode never waits) but the
// stream reports itself not writable.
const OUT_QUEUE = 1 << 20;

const isIPv4 = (s) => /^(\d{1,3})(\.\d{1,3}){3}$/.test(s) && s.split('.').every((x) => Number(x) < 256);
const isIPv6 = (s) => s.includes(':') && /^[0-9a-fA-F:.%a-zA-Z0-9]+$/.test(s);
const ipVersion = (s) => (isIPv4(s) ? 4 : isIPv6(s) ? 6 : 0);

// A standard stream: input the embedder pushes (push, end), output it
// receives (`sink`, called with each chunk, which it must copy if it keeps
// it). A terminal is a character device of kind TTY; otherwise reads and
// writes behave as a pipe's.
export class Channel extends Desc {
  constructor(kernel, { tty, readable, sink = null }) {
    super(tty ? KIND.TTY : KIND.PIPE, tty ? FT.CHAR : FT.UNKNOWN);
    this.k = kernel;
    this.tty = tty;
    this.canRead = readable;
    this.canWrite = !readable;
    this.sink = sink;
    this.chunks = [];
    this.size = 0;
    this.eof = false;
    this.backlog = 0;
  }
  push(u8) {
    if (u8.length === 0 || this.eof) return;
    this.chunks.push(u8.slice());
    this.size += u8.length;
    this.k.notify();
  }
  end() { this.eof = true; this.k.notify(); }
  read(u8) {
    if (!this.canRead) return -E.BADF;
    if (this.size === 0) return this.eof ? 0 : -E.AGAIN;
    let n = 0;
    while (n < u8.length && this.chunks.length > 0) {
      const head = this.chunks[0];
      const m = Math.min(head.length, u8.length - n);
      u8.set(head.subarray(0, m), n);
      n += m;
      if (m === head.length) this.chunks.shift(); else this.chunks[0] = head.subarray(m);
    }
    this.size -= n;
    return n;
  }
  write(u8) {
    if (!this.canWrite) return -E.BADF;
    if (this.sink !== null) this.sink(u8);
    return u8.length;
  }
  poll() {
    let bits = 0;
    if (this.canRead && (this.size > 0 || this.eof)) bits |= POLL.IN;
    if (this.canRead && this.eof && this.size === 0) bits |= POLL.HUP;
    if (this.canWrite && this.backlog < OUT_QUEUE) bits |= POLL.OUT;
    return bits;
  }
  nread() { return this.size; }
  seek() { return -E.SPIPE; }
  stat() {
    const t = BigInt(Date.now()) * 1000000n;
    const mode = this.tty ? S_IFCHR | 0o620 : S_IFIFO | 0o600;
    return {
      dev: 0n, ino: 0n, mode: BigInt(mode), nlink: 1n, uid: 0n, gid: 0n, rdev: 0n, size: BigInt(this.size),
      blksize: 4096n, blocks: 0n, atimeNs: t, mtimeNs: t, ctimeNs: t,
      isFile: () => false, isDirectory: () => false, isSymbolicLink: () => false,
      isCharacterDevice: () => this.tty, isBlockDevice: () => false, isFIFO: () => !this.tty, isSocket: () => false,
    };
  }
}

// setImmediate: a callback after the events already queued, without the
// clamping of nested timeouts.
function immediates() {
  const queue = new Map();
  let next = 1;
  const channel = new MessageChannel();
  channel.port1.onmessage = (e) => {
    const f = queue.get(e.data);
    if (f === undefined) return;
    queue.delete(e.data);
    f();
  };
  return {
    setImmediate(f) { const h = next++; queue.set(h, f); channel.port2.postMessage(h); return h; },
    clearImmediate(h) { queue.delete(h); },
    close() { queue.clear(); channel.port1.close(); },
  };
}

// The services. `fs` is the file system (a MemFS); `terminal` is
// {cols, rows} if the standard streams are a terminal, else null; `stdout`
// and `stderr` receive output; `pid` is the module's process id. Returns
// the `sys` object, with, beside node.mjs's services:
//   input(u8), endInput()   bytes for standard input; on a terminal the
//                           interrupt character (3) is an interrupt in
//                           normal mode, and in raw mode when the module is
//                           not reading standard input (else it is input).
//                           There is no other line discipline: no echo, no
//                           line editing, input is passed on as it comes.
//   interrupt()             an interrupt request, as SIGINT is on Node
//   resize(cols, rows)      a new terminal size (SIGWINCH to listeners)
export function webSystem({ fs, terminal = null, stdout = () => {}, stderr = () => {}, pid = 1, hostname = 'localhost' }) {
  const im = immediates();
  const signals = new Map();
  const channels = [];
  const t0 = performance.now();
  let raw = false;
  let interruptHandler = null;
  let size = terminal ? { cols: terminal.cols, rows: terminal.rows } : null;
  const canBlock = typeof SharedArrayBuffer === 'function' && typeof document === 'undefined';
  const sleeper = canBlock ? new Int32Array(new SharedArrayBuffer(4)) : null;
  const deliver = (signum) => { const f = signals.get(signum); if (f) f(signum); };

  const sys = {
    fs,
    monotonicNs: () => BigInt(Math.round((performance.timeOrigin + performance.now()) * 1e6)),
    cpuNs: () => BigInt(Math.round((performance.now() - t0) * 1e6)),
    now: () => performance.now(),
    setTimeout: (f, ms) => setTimeout(f, ms),
    clearTimeout: (h) => clearTimeout(h),
    setImmediate: im.setImmediate,
    clearImmediate: im.clearImmediate,
    identity: () => ({ uid: fs.uid, gid: fs.gid }),
    interfaces: () => [],
    onInterruptChar: null,
    // Calls f on interrupt() while armed. Disarmed (the module has never
    // yielded and is not waiting), an interrupt is still handed to f: the
    // kernel keeps it until the module next waits, since a page cannot end
    // the module the way a signal's default action ends a process.
    interruptSource(f) {
      interruptHandler = f;
      return { arm() {}, disarm() {} };
    },
    stdio(kernel, nfd) {
      const d = new Channel(kernel, {
        tty: terminal !== null, readable: nfd === 0,
        sink: nfd === 1 ? stdout : nfd === 2 ? stderr : null,
      });
      channels[nfd] = d;
      return d;
    },
    drainOutput: () => Promise.resolve(),
    preopen(kernel, path) {
      const nfd = fs.openSync(path, fs.constants.O_RDONLY | fs.constants.O_DIRECTORY);
      const d = new FileDesc({ fs }, nfd, path, FT.DIR, path, fileId(fs.fstatSync(nfd, { bigint: true })));
      d.canWrite = false;
      return d;
    },
    socket() { return -E.NOSYS; },
    spawn(kernel, req, started) { queueMicrotask(() => started(-E.NOSYS, 0)); },
    kill(target, signum) {
      if (target !== pid && target !== 0 && target !== -pid) return -E.SRCH;
      if (signum === 0) return 0;
      if (signum === SIGINT && interruptHandler && !signals.has(SIGINT)) { interruptHandler(); return 0; }
      if (!signals.has(signum)) return -E.PERM;
      deliver(signum);
      return 0;
    },
    getaddrinfo({ node, service, flags, family, socktype }, cb) {
      let port = 0;
      if (service !== null && service !== '') {
        if (!/^\d+$/.test(service)) return queueMicrotask(() => cb(EAI.SERVICE));
        port = Number(service);
        if (port > 65535) return queueMicrotask(() => cb(EAI.SERVICE));
      }
      const types = socktype ? [socktype] : [SOCK.STREAM, SOCK.DGRAM];
      const fam = family === 1 ? 4 : family === 2 ? 6 : 0;
      const finish = (addrs) => {
        const entries = [];
        for (const a of addrs) {
          const f = ipVersion(a) === 6 ? 'inet6' : 'inet';
          for (const t of types) entries.push({ socktype: t, addr: { family: f, address: a, port } });
        }
        queueMicrotask(() => cb(entries.length === 0 ? EAI.NONAME
          : { canon: (flags & AI.CANONNAME) && node ? node : '', entries }));
      };
      if (node === null || node === '' || node === 'localhost') {
        const both = node === 'localhost' || !(flags & AI.PASSIVE) ? ['127.0.0.1', '::1'] : ['0.0.0.0', '::'];
        return finish(both.filter((a) => fam === 0 || ipVersion(a) === fam));
      }
      const ip = ipVersion(node);
      if (ip !== 0) {
        if (fam !== 0 && fam !== ip) {
          if (fam === 6 && ip === 4 && (flags & AI.V4MAPPED)) return finish([`::ffff:${node}`]);
          return queueMicrotask(() => cb(EAI.NONAME));
        }
        return finish([node]);
      }
      return queueMicrotask(() => cb(flags & AI.NUMERICHOST ? EAI.NONAME : EAI.FAIL));
    },
    getnameinfo({ addr, flags }, cb) {
      queueMicrotask(() => cb(flags & NI.NAMEREQD && !(flags & NI.NUMERICHOST) ? EAI.NONAME
        : { host: addr.address, service: String(addr.port) }));
    },
    signal(signum, on, f) {
      if (signum <= 0 || signum > 31 || signum === 9 || signum === 19) return -E.INVAL;
      if (on) signals.set(signum, f); else signals.delete(signum);
      return 0;
    },
    ttyMode(desc, mode) {
      if (!(desc instanceof Channel) || !desc.tty) return -E.NOTTY;
      raw = mode !== 0;
      return 0;
    },
    ttySize(desc) {
      if (!(desc instanceof Channel) || !desc.tty || size === null) return -E.NOTTY;
      return { ...size };
    },
    resetTerminal() { raw = false; },
    watch() { return -E.NOSYS; },
    sysinfo() {
      const nav = typeof navigator === 'undefined' ? {} : navigator;
      const total = (nav.deviceMemory ?? 4) * 2 ** 30;
      return {
        pid, ppid: 0, ncpu: nav.hardwareConcurrency ?? 1, pageSize: 65536,
        total, free: total, constrained: 0, rss: 0, uptimeMs: Math.round(performance.now()),
        loadavg: [0, 0, 0], hostname,
      };
    },
    dispose() {
      signals.clear();
      im.close();
      raw = false;
    },

    // The embedder's side.
    input(u8) {
      const d = channels[0];
      if (!d) return;
      if (terminal !== null && u8.includes(3)) {
        // As a terminal's line discipline: in normal mode the interrupt
        // character is a signal; in raw mode it is input when the module
        // reads the terminal, else an interrupt.
        const signal = raw ? sys.onInterruptChar !== null && sys.onInterruptChar() : true;
        if (signal) {
          if (!raw) sys.interrupt();
          u8 = u8.filter((b) => b !== 3);
        }
      }
      d.push(u8);
    },
    endInput() { channels[0]?.end(); },
    interrupt() { if (interruptHandler) interruptHandler(); },
    resize(cols, rows) {
      if (size === null) return;
      size = { cols, rows };
      deliver(SIGWINCH);
    },
    get raw() { return raw; },
  };
  if (canBlock) sys.sleepSync = (ms) => { Atomics.wait(sleeper, 0, 0, ms); };
  return sys;
}
