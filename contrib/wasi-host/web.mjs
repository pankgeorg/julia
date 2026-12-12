// This file is a part of Julia. License is MIT: https://julialang.org/license

// The web platform backend of the host: the same services as node.mjs, from
// what a page or a dedicated worker has. Files are a MemFS (memfs.mjs); the
// standard streams and the terminal are byte channels the embedder connects
// (a terminal emulation, a log); TCP is loopback within the realm
// (loopback.mjs), which the embedder can connect to; there is no network,
// name resolution of names, child processes or host signals. Uses only
// ECMAScript, WebAssembly and web platform globals.
//
// What the module sees where a service does not exist:
//   socket            TCP on loopback addresses only (loopback.mjs); ENOSYS
//                     for other types and families
//   getaddrinfo       numeric addresses and "localhost" resolve; any other
//                     name fails with EAI_FAIL
//   getnameinfo       numeric answers; NI_NAMEREQD fails with EAI_NONAME
//   spawn             ENOSYS
//   kill              ESRCH: there is no other process (EPERM without
//                     process authority; a signal to the module's own pid
//                     never reaches the host; uv.mjs)
//   watch             individual regular files, nonrecursive
//   cpuNs             the time since the module started (no CPU time on the
//                     web platform)
//   sysinfo           total memory navigator.deviceMemory GiB, else 4 GiB;
//                     free memory the same; load average zero; resident
//                     size zero; uptime the time since the page started
//   statfs            capacity twice what the MemFS holds, at least 2^18
//                     blocks (memfs.mjs)
//   fsync, fdatasync  request a checkpoint on persistent mounts
//   sleepSync         only where Atomics.wait may block (a worker with
//                     SharedArrayBuffer, i.e. cross-origin isolated)

import { E, errnoOf, FT, POLL, KIND, Desc, byteText, stringBytes } from './kernel.mjs';
import { FileDesc, fileId, byteFileSystem } from './wasi.mjs';
import { Loopback } from './loopback.mjs';

const S_IFCHR = 0o020000, S_IFIFO = 0o010000;
const EAI = { NONAME: -1001, AGAIN: -1002, FAIL: -1003, FAMILY: -1004, SERVICE: -1005, NODATA: -1006 };
const AI = { PASSIVE: 1, CANONNAME: 2, NUMERICHOST: 4, V4MAPPED: 8, ALL: 16, ADDRCONFIG: 32, NUMERICSERV: 64 };
const NI = { NUMERICHOST: 1, NUMERICSERV: 2, NOFQDN: 4, NAMEREQD: 8, DGRAM: 16 };
const SOCK = { STREAM: 1, DGRAM: 2 };
const SIGWINCH = 28;
// Output the embedder has not taken is kept up to this many bytes; a write
// beyond it is still taken (a write in blocking mode never waits) but the
// stream reports itself not writable.
const OUT_QUEUE = 1 << 20;

// Numeric addresses as inet_pton reads them: IPv4 as four decimal parts of
// at most 255; IPv6 as eight groups of one to four hexadecimal digits, the
// last two of which may be an IPv4 address, with at most one "::" standing
// for one or more zero groups, and an optional "%zone". Anything else is a
// name.
const isIPv4 = (s) => /^(25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)(\.(25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)){3}$/.test(s);
function isIPv6(s) {
  const zone = s.indexOf('%');
  if (zone >= 0) {
    if (!/^[0-9A-Za-z._~-]+$/.test(s.slice(zone + 1))) return false;
    s = s.slice(0, zone);
  }
  const halves = s.split('::');
  if (halves.length > 2) return false;
  const groups = (h, last) => {
    if (h === '') return 0;
    const parts = h.split(':');
    let n = 0;
    for (let i = 0; i < parts.length; i++) {
      if (last && i === parts.length - 1 && isIPv4(parts[i])) n += 2;
      else if (/^[0-9A-Fa-f]{1,4}$/.test(parts[i])) n += 1;
      else return -1;
    }
    return n;
  };
  if (halves.length === 1) return groups(s, true) === 8;
  const head = groups(halves[0], false), tail = groups(halves[1], true);
  return head >= 0 && tail >= 0 && head + tail <= 7;
}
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
// and `stderr` receive output; `pid` is the module's process id. An
// optional `downloadOrigin` (an HTTP(S) URL's origin) restricts guest
// downloads after proxy mapping and refuses all redirects. Returns the
// `sys` object, with, beside node.mjs's services:
//   input(u8), endInput()   bytes for standard input; on a terminal the
//                           interrupt character (3) is an interrupt in
//                           normal mode, and in raw mode when the module is
//                           not reading standard input (else it is input).
//                           There is no other line discipline: no echo, no
//                           line editing, input is passed on as it comes.
//   interrupt()             an interrupt request, as SIGINT is on Node
//   resize(cols, rows)      a new terminal size (SIGWINCH to listeners)
//   connect(port, options)  a byte stream to the module's listening socket
//                           on loopback port `port` (Loopback.connect)
export function webSystem({ fs, terminal = null, stdout = () => {}, stderr = () => {}, pid = 1, hostname = 'localhost',
  downloadProxy = {}, downloadOrigin = null }) {
  if (downloadOrigin !== null && (!/^https?:\/\//.test(downloadOrigin) || new URL(downloadOrigin).origin !== downloadOrigin))
    throw new TypeError('downloadOrigin must be an HTTP(S) origin');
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
  const net = new Loopback();

  const sys = {
    fs: byteFileSystem(fs, stringBytes),
    canSpawn: false,
    fetch(url, init) {
      if (Object.hasOwn(downloadProxy, url.origin)) {
        const prefix = downloadProxy[url.origin];
        const { protocol, origin, href } = globalThis.location;
        const base = protocol === 'blob:' && origin !== 'null' && String(prefix).startsWith('/') ? origin : href;
        const proxy = new URL(prefix, base);
        if (origin === 'null' || proxy.origin !== origin || (proxy.protocol !== 'http:' && proxy.protocol !== 'https:'))
          throw new TypeError('download proxy must be same-origin and use HTTP(S)');
        const ambiguousPath = /%(?:0[0-9a-f]|1[0-9a-f]|20|23|25|2e|2f|3b|3f|5c|7f)|[;]|\/\//i;
        if (ambiguousPath.test(proxy.pathname)) throw new TypeError('ambiguous download proxy prefix');
        if (ambiguousPath.test(url.pathname))
          throw new TypeError('ambiguous download proxy path');
        proxy.pathname = proxy.pathname.replace(/\/$/, '') + url.pathname;
        proxy.search = url.search;
        const headers = new Headers(init.headers);
        for (const name of ['Authorization', 'Proxy-Authorization', 'Cookie', 'Cookie2']) headers.delete(name);
        url = proxy;
        init = { ...init, headers, redirect: 'error' };
      }
      if (downloadOrigin !== null) {
        if (url.origin !== downloadOrigin || (url.protocol !== 'http:' && url.protocol !== 'https:'))
          throw new TypeError('download is outside the configured origin');
        init = { ...init, redirect: 'error' };
      }
      return globalThis.fetch(url, init);
    },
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
    directoryPath: fs.directoryPathSync,
    openDirectoryFd: fs.openDirectorySync,
    preopen(kernel, path) {
      const nfd = fs.openSync(path, fs.constants.O_RDONLY | fs.constants.O_DIRECTORY);
      const root = byteText(path);
      const d = new FileDesc(sys, nfd, root, FT.DIR, root, fileId(fs.fstatSync(nfd, { bigint: true })));
      d.canWrite = false;
      return d;
    },
    socket: (kernel, family, type) => net.socket(kernel, family, type),
    spawn(kernel, req, started) { queueMicrotask(() => started(-E.NOSYS, 0)); },
    kill(pid, signum, foreign) { return foreign ? -E.SRCH : -E.PERM; },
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
    watch(path, recursive, cb) {
      if (recursive || !fs.watchFile) return -E.NOSYS;
      const name = stringBytes(path.slice(path.lastIndexOf('/') + 1));
      try { return fs.watchFile(stringBytes(path), (bits) => cb(0, bits, name)); }
      catch (e) { return -errnoOf(e); }
    },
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
      net.dispose();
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
    connect: (port, options) => net.connect(port, options),
    loopback: net,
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
