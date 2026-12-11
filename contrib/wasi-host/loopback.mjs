// This file is a part of Julia. License is MIT: https://julialang.org/license

// TCP over loopback with no network under it, for a host that has no
// sockets (web.mjs): the module listens on and connects to loopback
// addresses as on any host, and the embedder opens byte streams to the
// module's listening sockets. Nothing leaves the realm that runs the
// module.
//
// What the module sees:
//   bind, listen   loopback (127.0.0.0/8, ::1, IPv4-mapped 127.0.0.0/8) and
//                  wildcard addresses; any other address EADDRNOTAVAIL; a
//                  port in use EADDRINUSE; port 0 an unused port from
//                  49152. As on Linux, backlog + 1 connections (at most
//                  4097) wait to be accepted; further ones are refused.
//   connect        to a loopback or wildcard address with a listener that
//                  has room: EINPROGRESS, then writable; otherwise
//                  EINPROGRESS, then SO_ERROR ECONNREFUSED; any other
//                  address ENETUNREACH. An inet6 socket reaches inet
//                  listeners through IPv4-mapped addresses unless
//                  IPV6_V6ONLY; an inet6 wildcard listener without it takes
//                  inet connections and sees their addresses IPv4-mapped.
//   reads, writes  in order, without loss. At most WINDOW bytes its reader
//                  has not read are held for a socket: a write in
//                  non-blocking mode takes what fits (EAGAIN when nothing
//                  does), and the socket is writable again once the reader
//                  takes some; a write in blocking mode is taken whole, as
//                  on every stream of this host (Desc.write). After the
//                  peer shuts down writing, reads see end of file once what
//                  arrived is read; after it closes, writes also fail with
//                  EPIPE and the socket polls writable, so that no writer
//                  waits for it.
//   UDP, local     sockets of other types and families: ENOSYS, as before
//
// The embedder's side (Loopback.connect) is a LoopbackConnection, whose
// callbacks run from a microtask, never inside the module's call. A worker
// that runs the module (web-worker.mjs) relays connections to its page
// through WorkerLoopback, with at most WINDOW bytes in messages and
// buffers per direction of each connection.

import { E, FT, POLL, KIND, Desc } from './kernel.mjs';

const SOCK_STREAM = 1;
const EPHEMERAL = 49152;
const SOMAXCONN = 4096;
const SO = { ERROR: 1, TYPE: 7, ACCEPTCONN: 8, SNDBUF: 5, RCVBUF: 6, V6ONLY: 14 };
export const WINDOW = 1 << 18;
// The most bytes one ondata call (and one relayed message) carries.
const CHUNK = 1 << 16;
const MAPPED = '::ffff:';

const failure = (code, message) => Object.assign(new Error(message), { code });

const ipv4 = (s) => {
  const m = /^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/.exec(s);
  if (m === null) return null;
  const b = m.slice(1).map(Number);
  return b.every((x) => x <= 255) ? b : null;
};
const ipv6 = (s) => {
  const m = /^(.*:)(\d+\.\d+\.\d+\.\d+)$/.exec(s);
  if (m !== null) {
    const b = ipv4(m[2]);
    if (b === null) return null;
    s = `${m[1]}${((b[0] << 8) | b[1]).toString(16)}:${((b[2] << 8) | b[3]).toString(16)}`;
  }
  const halves = s.split('::');
  if (halves.length > 2) return null;
  const groups = (x) => (x === '' ? [] : x.split(':'));
  const head = groups(halves[0]);
  const tail = halves.length === 2 ? groups(halves[1]) : [];
  if (!head.concat(tail).every((g) => /^[0-9a-f]{1,4}$/i.test(g))) return null;
  const gap = 8 - head.length - tail.length;
  if (halves.length === 2 ? gap < 1 : gap !== 0) return null;
  return head.concat(new Array(gap).fill('0'), tail).map((g) => parseInt(g, 16));
};
// As uv.mjs writes the module's inet6 addresses.
const ipv6Text = (w) => {
  if (w.slice(0, 5).every((x) => x === 0) && w[5] === 0xffff) return `${MAPPED}${w[6] >> 8}.${w[6] & 255}.${w[7] >> 8}.${w[7] & 255}`;
  let best = -1, len = 0;
  for (let i = 0; i < 8;) {
    if (w[i] !== 0) { i++; continue; }
    let j = i;
    while (j < 8 && w[j] === 0) j++;
    if (j - i > len && j - i > 1) { best = i; len = j - i; }
    i = j;
  }
  const hex = (a) => a.map((x) => x.toString(16)).join(':');
  return best < 0 ? hex(w) : `${hex(w.slice(0, best))}::${hex(w.slice(best + len))}`;
};
// {family, address} for a numeric IP address, in the form the module's
// addresses take; null for anything else.
export function parseAddress(s) {
  if (typeof s !== 'string' || s.length > 45) return null;
  const b = ipv4(s);
  if (b !== null) return { family: 'inet', address: b.join('.') };
  const w = ipv6(s);
  return w === null ? null : { family: 'inet6', address: ipv6Text(w) };
}

// The IPv4 address an IPv4-mapped inet6 address stands for, or null.
const mappedV4 = (a) => (a.family === 'inet6' && a.address.startsWith(MAPPED) && a.address.includes('.')
  ? a.address.slice(MAPPED.length) : null);
// `a` as an address of `family`; an inet address and its IPv4-mapped form
// are the same address.
const inFamily = (a, family) => {
  if (a.family === family) return a;
  return { ...a, family, address: family === 'inet6' ? MAPPED + a.address : mappedV4(a) };
};
const isWildcard = (a) => a.address === '0.0.0.0' || a.address === '::';
const isLoopback = (a) => {
  const v4 = a.family === 'inet' ? a.address : mappedV4(a);
  return v4 !== null ? v4.startsWith('127.') : a.address === '::1';
};
const loopbackOf = (family) => (family === 'inet6' ? '::1' : '127.0.0.1');
// The address a connection to the loopback address `target` comes from.
const sourceFor = (target) => (target.family === 'inet' ? '127.0.0.1'
  : mappedV4(target) !== null ? `${MAPPED}127.0.0.1` : '::1');
const isEndpoint = (a) => a !== null && typeof a === 'object' && parseAddress(a.address)?.family === a.family
  && Number.isInteger(a.port) && a.port >= 0 && a.port <= 65535;

class ByteQueue {
  constructor() { this.chunks = []; this.size = 0; }
  push(u8) { this.chunks.push(u8); this.size += u8.length; }
  take(u8) {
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
  clear() { this.chunks = []; this.size = 0; }
}

// Both ends of a connection are endpoints, which their peer calls:
// room() (bytes it takes now), receive(u8) (its own copy, at most room()
// bytes), ended() (the peer will write no more), closed() (the peer is
// gone, at once: nothing more is taken from or given to it), drained()
// (the peer read some of what this end wrote).

// The module's side of a connection, or a listening socket.
class LoopSocket extends Desc {
  constructor(net, kernel, family) {
    super(KIND.TCP, FT.STREAM);
    this.net = net;
    this.k = kernel;
    this.family = family;
    this.state = 'new';
    this.local = null;
    this.remote = null;
    this.peer = null;
    this.inbox = new ByteQueue();
    this.eof = false;
    this.peerGone = false;
    this.writeEnded = false;
    this.acceptq = [];
    this.backlog = 0;
    this.soError = 0;
    this.opts = {};
  }
  room() { return this.state === 'connected' ? Math.max(0, WINDOW - this.inbox.size) : 0; }
  receive(u8) { if (this.state === 'connected') { this.inbox.push(u8); this.k.notify(); } }
  ended() { this.eof = true; this.k.notify(); }
  closed() { this.eof = true; this.peerGone = true; this.k.notify(); }
  drained() { this.k.notify(); }

  bind(addr) {
    if (this.state !== 'new') return -E.INVAL;
    if (addr.family !== this.family) return -E.AFNOSUPPORT;
    const a = parseAddress(addr.address);
    if (a === null || a.family !== this.family) return -E.INVAL;
    if (!isLoopback(a) && !isWildcard(a)) return -E.ADDRNOTAVAIL;
    const port = addr.port === 0 ? this.net.freePort(this.family) : addr.port;
    if (port === 0 || this.net.inUse(this.family, port, this)) return -E.ADDRINUSE;
    this.local = { family: this.family, address: a.address, port };
    this.net.bound.add(this);
    this.state = 'bound';
    return 0;
  }
  listen(backlog = SOMAXCONN) {
    if (this.state === 'new') {
      const r = this.bind({ family: this.family, address: this.family === 'inet6' ? '::' : '0.0.0.0', port: 0 });
      if (r < 0) return r;
    }
    if (this.state !== 'bound' && this.state !== 'listening') return -E.INVAL;
    this.backlog = backlog < 0 || backlog > SOMAXCONN ? SOMAXCONN : backlog;
    this.state = 'listening';
    return 0;
  }
  full() { return this.acceptq.length > this.backlog; }
  // A connection to this listener from `peer` at `remote`, made to
  // `dialed`; returns the module's end, queued for accept.
  arrive(peer, remote, dialed) {
    const s = new LoopSocket(this.net, this.k, this.family);
    s.state = 'connected';
    s.local = { family: this.family, address: inFamily(dialed, this.family).address, port: this.local.port };
    s.remote = inFamily(remote, this.family);
    s.peer = peer;
    this.acceptq.push(s);
    this.k.notify();
    return s;
  }
  accept() {
    if (this.state !== 'listening') return -E.INVAL;
    if (this.acceptq.length === 0) return -E.AGAIN;
    return this.acceptq.shift();
  }
  connect(addr) {
    if (this.state === 'connecting') return -E.ALREADY;
    if (this.state === 'connected') return -E.ISCONN;
    if (this.state === 'listening' || this.state === 'failed') return -E.INVAL;
    if (addr.family !== this.family) return -E.AFNOSUPPORT;
    const a = parseAddress(addr.address);
    if (a === null || a.family !== this.family) return -E.INVAL;
    if (!isLoopback(a) && !isWildcard(a)) return -E.NETUNREACH;
    if (mappedV4(a) !== null && this.opts[SO.V6ONLY]) return -E.NETUNREACH;
    const target = { family: this.family, address: isWildcard(a) ? loopbackOf(this.family) : a.address, port: addr.port };
    if (this.state === 'new') {
      const port = this.net.freePort(this.family);
      if (port === 0) return -E.ADDRNOTAVAIL;
      this.local = { family: this.family, address: sourceFor(target), port };
      this.net.bound.add(this);
    } else if (isWildcard(this.local)) {
      this.local = { ...this.local, address: sourceFor(target) };
    }
    this.state = 'connecting';
    queueMicrotask(() => {
      if (this.state !== 'connecting') return;
      const listener = this.net.listener(target);
      if (listener === null || listener.full()) {
        this.state = 'failed';
        this.soError = E.CONNREFUSED;
      } else {
        this.peer = listener.arrive(this, this.local, target);
        this.remote = target;
        this.state = 'connected';
      }
      this.k.notify();
    });
    return -E.INPROGRESS;
  }
  read(u8) {
    if (!this.canRead) return -E.BADF;
    if (this.inbox.size > 0) {
      const n = this.inbox.take(u8);
      if (n > 0 && !this.peerGone) this.peer.drained();
      return n;
    }
    if (this.eof) return 0;
    if (this.state === 'connected') return -E.AGAIN;
    return -E.NOTCONN;
  }
  write(u8, all = false) {
    if (!this.canWrite) return -E.BADF;
    if (this.state !== 'connected') return this.state === 'failed' ? -E.PIPE : -E.NOTCONN;
    if (this.writeEnded || this.peerGone) return -E.PIPE;
    if (u8.length === 0) return 0;
    const n = all ? u8.length : Math.min(u8.length, this.peer.room());
    if (n === 0) return -E.AGAIN;
    this.peer.receive(u8.slice(0, n));
    return n;
  }
  poll(interest = POLL.IN | POLL.OUT) {
    switch (this.state) {
      case 'listening': return this.acceptq.length > 0 ? POLL.IN : 0;
      case 'failed': return POLL.OUT | POLL.ERR;
      case 'connected': {
        let bits = 0;
        if (this.canRead && (interest & POLL.IN) && (this.inbox.size > 0 || this.eof)) bits |= POLL.IN;
        if (this.canWrite && !this.writeEnded && (this.peerGone || this.peer.room() > 0)) bits |= POLL.OUT;
        if (this.eof && this.inbox.size === 0 && (this.writeEnded || this.peerGone)) bits |= POLL.HUP;
        return bits;
      }
      default: return 0;
    }
  }
  nread() { return this.inbox.size; }
  shutdown(how) {
    if (this.state !== 'connected') return -E.NOTCONN;
    if ((how & 2) && !this.writeEnded) {
      this.writeEnded = true;
      if (!this.peerGone) this.peer.ended();
    }
    return 0;
  }
  sockname() { return this.local ?? { family: this.family, address: this.family === 'inet6' ? '::' : '0.0.0.0', port: 0 }; }
  peername() { return this.state === 'connected' ? this.remote : -E.NOTCONN; }
  setopt(opt, value) { this.opts[opt] = value; return 0; }
  getopt(opt) {
    if (opt === SO.ERROR) { const v = this.soError; this.soError = 0; return v; }
    if (opt === SO.TYPE) return SOCK_STREAM;
    if (opt === SO.ACCEPTCONN) return this.state === 'listening' ? 1 : 0;
    if (opt === SO.SNDBUF || opt === SO.RCVBUF) return this.opts[opt] ?? WINDOW;
    return this.opts[opt] ?? 0;
  }
  // What the peer already received stays readable to it; what this socket
  // had not read is dropped.
  release() {
    this.net.bound.delete(this);
    if (this.state === 'connected' && !this.peerGone) this.peer.closed();
    this.peer = null;
    this.peerGone = true;
    this.inbox.clear();
    this.state = 'closed';
    for (const s of this.acceptq.splice(0)) s.release();
  }
}

// The embedder's side of a connection to a listening socket of the module.
//   write(u8)   sends a copy of the first bytes of u8 that the module has
//               room for (`space`) and returns how many; throws an Error
//               with code 'EPIPE' after end() or close(), or once the
//               module closed its socket
//   end()       sends end of file (the module reads 0); reading goes on
//   close()     ends and drops what arrives afterwards
//   pause(), resume()   hold back and resume ondata
// Callbacks: ondata(u8) (its own copy, at most 64 KiB), ondrain() (the
// module read some of what was written: `space` grew), onend() (the
// module shut down writing or closed), onclose() (the connection is over:
// the module closed its socket or ended, or close() was called; last, and
// once). `local` and `remote` are the addresses as the module sees them
// (remote is the listener's).
export class LoopbackConnection {
  constructor(net, { ondata = () => {}, onend = () => {}, onclose = () => {}, ondrain = () => {} } = {}) {
    this.net = net;
    this.ondata = ondata;
    this.onend = onend;
    this.onclose = onclose;
    this.ondrain = ondrain;
    this.peer = null;
    this.local = null;
    this.remote = null;
    this.inbox = new ByteQueue();
    this.paused = false;
    this.ending = false;
    this.dropping = false;
    this.gotEnd = false;
    this.peerGone = false;
    this.drainDue = false;
    this.endSent = false;
    this.done = false;
    this.scheduled = false;
  }
  room() { return Math.max(0, WINDOW - this.inbox.size); }
  receive(u8) { if (!this.dropping) { this.inbox.push(u8); this.schedule(); } }
  ended() { this.gotEnd = true; this.schedule(); }
  closed() { this.gotEnd = true; this.peerGone = true; this.schedule(); }
  drained() { this.drainDue = true; this.schedule(); }
  schedule() {
    if (this.scheduled || this.done) return;
    this.scheduled = true;
    queueMicrotask(() => { this.scheduled = false; this.flush(); });
  }
  flush() {
    while (!this.done && !this.dropping && !this.paused && this.inbox.size > 0) {
      const u8 = new Uint8Array(Math.min(this.inbox.size, CHUNK));
      this.inbox.take(u8);
      if (!this.peerGone) this.peer.drained();
      this.ondata(u8);
    }
    if (this.done) return;
    if (this.drainDue) {
      this.drainDue = false;
      if (!this.ending) this.ondrain();
    }
    const empty = this.inbox.size === 0;
    if (empty && this.gotEnd && !this.endSent && !this.dropping && !this.done) {
      this.endSent = true;
      this.onend();
    }
    if (!this.done && (this.dropping || (empty && this.peerGone))) {
      this.done = true;
      this.inbox.clear();
      this.net.connections.delete(this);
      this.onclose();
    }
  }
  get space() { return this.ending || this.peerGone ? 0 : this.peer.room(); }
  // Bytes written that the module has not read yet.
  get queued() { return this.peerGone ? 0 : this.peer.inbox.size; }
  write(u8) {
    if (!(u8 instanceof Uint8Array)) throw new TypeError('write takes a Uint8Array');
    if (this.ending || this.peerGone) throw failure('EPIPE', 'write EPIPE');
    const n = Math.min(u8.length, this.peer.room());
    if (n > 0) this.peer.receive(u8.slice(0, n));
    return n;
  }
  end() {
    if (this.ending) return;
    this.ending = true;
    if (!this.peerGone) this.peer.ended();
  }
  close() {
    if (this.dropping || this.done) return;
    this.ending = true;
    this.dropping = true;
    this.inbox.clear();
    if (!this.peerGone) {
      this.peerGone = true;
      this.peer.closed();
    }
    this.schedule();
  }
  pause() { this.paused = true; }
  resume() {
    if (!this.paused) return;
    this.paused = false;
    this.schedule();
  }
  // The module is gone: what it sent is delivered, then onend and onclose.
  settle() {
    this.paused = false;
    if (!this.peerGone) this.peer.closed();
    this.closed();
  }
}

export class Loopback {
  constructor() {
    this.bound = new Set();
    this.next = EPHEMERAL;
    this.connections = new Set();
  }
  // Whether a socket other than `except`, or an embedder connection, holds
  // a port of `family`, wildcard and specific addresses alike.
  inUse(family, port, except = null) {
    for (const s of this.bound) if (s !== except && s.family === family && s.local?.port === port) return true;
    for (const c of this.connections) if (c.local.family === family && c.local.port === port) return true;
    return false;
  }
  freePort(family) {
    for (let i = 0; i < 65536 - EPHEMERAL; i++) {
      const port = this.next;
      this.next = this.next === 65535 ? EPHEMERAL : this.next + 1;
      if (!this.inUse(family, port)) return port;
    }
    return 0;
  }
  // The listening socket a connection to `target` reaches, or null: one on
  // its port bound to its address or a wildcard, an inet one for an
  // IPv4-mapped address, or else an inet6 wildcard listener without
  // IPV6_V6ONLY for an inet address.
  listener(target) {
    const v4 = target.family === 'inet' ? target.address : mappedV4(target);
    let fallback = null;
    for (const s of this.bound) {
      if (s.state !== 'listening' || s.local.port !== target.port) continue;
      if (v4 === null) {
        if (s.family === 'inet6' && (s.local.address === '::' || s.local.address === target.address)) return s;
      } else if (s.family === 'inet') {
        if (s.local.address === '0.0.0.0' || s.local.address === v4) return s;
      } else if (!s.opts[SO.V6ONLY] && (s.local.address === '::' || s.local.address === MAPPED + v4)) {
        fallback = s;
      }
    }
    return fallback;
  }
  // sys.socket: TCP sockets of the inet families; anything else ENOSYS.
  socket(kernel, family, type) {
    if (type !== SOCK_STREAM || (family !== 'inet' && family !== 'inet6')) return -E.NOSYS;
    return new LoopSocket(this, kernel, family);
  }
  // A connection from the embedder to the module's listener on `port` at
  // `address` (default 127.0.0.1). Throws an Error with code 'EINVAL' for
  // a port or address that is not one, 'ENETUNREACH' for an address that
  // is not loopback, 'ECONNREFUSED' when nothing listens there or its
  // backlog is full, 'EADDRNOTAVAIL' when no port is free.
  connect(port, { address = '127.0.0.1', ...callbacks } = {}) {
    const a = parseAddress(address);
    if (!Number.isInteger(port) || port < 1 || port > 65535 || a === null) throw failure('EINVAL', `connect EINVAL ${address}:${port}`);
    if (!isLoopback(a) && !isWildcard(a)) throw failure('ENETUNREACH', `connect ENETUNREACH ${address}:${port}`);
    const target = { family: a.family, address: isWildcard(a) ? loopbackOf(a.family) : a.address, port };
    const listener = this.listener(target);
    if (listener === null || listener.full()) throw failure('ECONNREFUSED', `connect ECONNREFUSED ${address}:${port}`);
    const local = this.freePort(a.family);
    if (local === 0) throw failure('EADDRNOTAVAIL', `connect EADDRNOTAVAIL ${address}:${port}`);
    const c = new LoopbackConnection(this, callbacks);
    c.local = { family: a.family, address: sourceFor(target), port: local };
    c.remote = target;
    c.peer = listener.arrive(c, c.local, target);
    this.connections.add(c);
    return c;
  }
  // The module is gone (its sockets close with its kernel): settles every
  // embedder connection.
  dispose() {
    for (const c of [...this.connections]) c.settle();
  }
}

const REFUSALS = new Set(['ECONNREFUSED', 'ENETUNREACH', 'EADDRNOTAVAIL', 'EINVAL']);
// Stream ids, unique among all WorkerLoopback objects of this realm.
let nextStream = 1;

// The page's side of one relayed connection: as LoopbackConnection for
// the embedder, without pause and resume. `space` is what the worker has
// acknowledged room for.
class RelayedConnection {
  constructor(owner, id, { ondata = () => {}, onend = () => {}, onclose = () => {}, ondrain = () => {} }, resolve, reject) {
    this.owner = owner;
    this.id = id;
    this.ondata = ondata;
    this.onend = onend;
    this.onclose = onclose;
    this.ondrain = ondrain;
    this.resolve = resolve;
    this.reject = reject;
    this.local = null;
    this.remote = null;
    this.state = 'connecting';
    this.credit = WINDOW;
    this.ending = false;
    this.endSent = false;
  }
  post(m, transfer = []) { this.owner.worker.postMessage({ type: 'loopback', id: this.id, ...m }, transfer); }
  // A message from the worker; one that is not well formed for this
  // connection's state is ignored.
  receive(m) {
    switch (m.op) {
      case 'connected':
        if (this.state !== 'connecting' || !isEndpoint(m.local) || !isEndpoint(m.remote)) return;
        this.local = { family: m.local.family, address: m.local.address, port: m.local.port };
        this.remote = { family: m.remote.family, address: m.remote.address, port: m.remote.port };
        this.state = 'open';
        this.resolve(this);
        return;
      case 'refused':
      case 'invalid':
        if (this.state !== 'connecting') return;
        this.state = 'done';
        this.owner.open.delete(this.id);
        this.reject(failure(m.op === 'invalid' ? 'EINVAL' : REFUSALS.has(m.code) ? m.code : 'ECONNREFUSED',
          typeof m.message === 'string' ? m.message : 'connect refused'));
        return;
      case 'data':
        if (this.state !== 'open' || !(m.bytes instanceof Uint8Array) || m.bytes.length === 0 || m.bytes.length > CHUNK) return;
        try { this.ondata(m.bytes); } finally { if (this.state === 'open') this.post({ op: 'ack', n: m.bytes.length }); }
        return;
      case 'ack':
        if (this.state !== 'open' || !Number.isSafeInteger(m.n) || m.n < 1 || m.n > WINDOW - this.credit) return;
        this.credit += m.n;
        if (!this.ending) this.ondrain();
        return;
      case 'end':
        if (this.state !== 'open' || this.endSent) return;
        this.endSent = true;
        this.onend();
        return;
      case 'close':
        if (this.state !== 'open') return;
        this.owner.open.delete(this.id);
        this.settle();
        return;
      default:
    }
  }
  // The module's side is gone.
  settle() {
    if (this.state === 'connecting') {
      this.state = 'done';
      this.reject(failure('ECONNREFUSED', 'the module ended'));
      return;
    }
    if (this.state !== 'open') return;
    this.state = 'done';
    if (!this.endSent) { this.endSent = true; this.onend(); }
    this.onclose();
  }
  get space() { return this.state === 'open' && !this.ending ? this.credit : 0; }
  write(u8) {
    if (!(u8 instanceof Uint8Array)) throw new TypeError('write takes a Uint8Array');
    if (this.state !== 'open' || this.ending) throw failure('EPIPE', 'write EPIPE');
    const n = Math.min(u8.length, this.credit);
    if (n > 0) {
      const bytes = u8.slice(0, n);
      this.credit -= n;
      this.post({ op: 'data', bytes }, [bytes.buffer]);
    }
    return n;
  }
  end() {
    if (this.state !== 'open' || this.ending) return;
    this.ending = true;
    this.post({ op: 'end' });
  }
  close() {
    if (this.state !== 'open') return;
    this.ending = true;
    this.state = 'done';
    this.owner.open.delete(this.id);
    this.post({ op: 'close' });
    queueMicrotask(() => this.onclose());
  }
}

// The page's side of connections that a worker running the module
// (web-worker.mjs) relays: connect(port, {address, ondata, ondrain, onend,
// onclose}) resolves to an object with space, write, end and close as
// LoopbackConnection's, or rejects as Loopback.connect throws. The
// worker's 'exit' and 'error' messages settle every connection, as
// dispose() does, which an embedder that terminates the worker calls.
export class WorkerLoopback {
  constructor(worker) {
    this.worker = worker;
    this.open = new Map();
    this.stopped = false;
    worker.addEventListener('message', (e) => {
      const m = e.data;
      if (m?.type === 'exit' || m?.type === 'error') this.dispose();
      else if (m?.type === 'loopback') this.open.get(m.id)?.receive(m);
    });
  }
  connect(port, { address = '127.0.0.1', ...callbacks } = {}) {
    if (this.stopped) return Promise.reject(failure('ECONNREFUSED', 'the module ended'));
    const id = nextStream++;
    return new Promise((resolve, reject) => {
      const c = new RelayedConnection(this, id, callbacks, resolve, reject);
      this.open.set(id, c);
      c.post({ op: 'connect', port, address });
    });
  }
  dispose() {
    this.stopped = true;
    const open = [...this.open.values()];
    this.open.clear();
    for (const c of open) c.settle();
  }
}

// Why a message from the page is malformed, or null.
function malformed(m) {
  switch (m.op) {
    case 'connect':
      if (!Number.isInteger(m.port) || m.port < 1 || m.port > 65535) return 'port: an integer from 1 to 65535';
      if (m.address !== undefined && parseAddress(m.address) === null) return 'address: a numeric IP address';
      return null;
    case 'data':
      return m.bytes instanceof Uint8Array && m.bytes.length > 0 && m.bytes.length <= WINDOW ? null
        : `bytes: a Uint8Array of 1 to ${WINDOW} bytes`;
    case 'ack':
      return Number.isSafeInteger(m.n) && m.n > 0 && m.n <= WINDOW ? null : `n: a byte count from 1 to ${WINDOW}`;
    case 'end':
    case 'close':
      return null;
    default:
      return 'op: connect, data, ack, end or close';
  }
}

// The worker's side of WorkerLoopback: handles a {type: 'loopback'}
// message from the page with the module's Loopback `net`; `open` maps the
// worker's stream ids to their state; `post` sends a message to the page.
// A malformed message, or one that does not fit the stream it names, is
// answered with {op: 'invalid'} and changes nothing; one for a stream that
// is gone is dropped.
export function relayLoopback(net, open, m, post) {
  if (m === null || typeof m !== 'object' || !Number.isSafeInteger(m.id) || m.id < 1) return;
  const reply = (r) => post({ type: 'loopback', id: m.id, ...r });
  const why = malformed(m);
  if (why !== null) { reply({ op: 'invalid', message: why }); return; }
  const s = open.get(m.id);
  if (m.op === 'connect') {
    if (s !== undefined) { reply({ op: 'invalid', message: `stream ${m.id} is open` }); return; }
    // credited: bytes from the page not yet acknowledged; unacked: bytes
    // sent to the page that it has not acknowledged.
    const r = { c: null, credited: 0, unacked: 0 };
    try {
      r.c = net.connect(m.port, {
        address: m.address,
        ondata: (bytes) => {
          r.unacked += bytes.length;
          if (r.unacked > WINDOW - CHUNK) r.c.pause();
          reply({ op: 'data', bytes });
        },
        ondrain: () => {
          const n = r.credited - r.c.queued;
          if (n > 0) { r.credited -= n; reply({ op: 'ack', n }); }
        },
        onend: () => reply({ op: 'end' }),
        onclose: () => { if (open.get(m.id) === r) open.delete(m.id); reply({ op: 'close' }); },
      });
    } catch (e) {
      reply({ op: 'refused', code: e.code, message: e.message });
      return;
    }
    open.set(m.id, r);
    reply({ op: 'connected', local: r.c.local, remote: r.c.remote });
    return;
  }
  if (s === undefined) return;
  if (m.op === 'data') {
    if (s.c.ending || s.c.peerGone) return;
    if (m.bytes.length > s.c.space) { reply({ op: 'invalid', message: 'bytes beyond the window' }); return; }
    s.c.write(m.bytes);
    s.credited += m.bytes.length;
  } else if (m.op === 'ack') {
    if (m.n > s.unacked) { reply({ op: 'invalid', message: 'acknowledges bytes not sent' }); return; }
    s.unacked -= m.n;
    if (s.unacked <= WINDOW - CHUNK) s.c.resume();
  } else if (m.op === 'end') {
    s.c.end();
  } else {
    open.delete(m.id);
    s.c.close();
  }
}
