// This file is a part of Julia. License is MIT: https://julialang.org/license

// TCP over loopback with no network under it, for a host that has no
// sockets (web.mjs): the module listens on and connects to loopback
// addresses as on any host, and the embedder opens byte streams to the
// module's listening sockets. Nothing leaves the realm that runs the
// module.
//
// What the module sees:
//   bind, listen   loopback (127.0.0.0/8, ::1) and wildcard addresses;
//                  any other address EADDRNOTAVAIL; a port in use
//                  EADDRINUSE; port 0 an unused port from 49152
//   connect        to a loopback or wildcard address with a listener:
//                  EINPROGRESS, then writable; without one, EINPROGRESS,
//                  then SO_ERROR ECONNREFUSED; any other address
//                  ENETUNREACH
//   reads, writes  in order, without loss; a write never waits (what the
//                  peer has not read is queued without bound); after the
//                  peer shuts down writing, reads see end of file; after it
//                  closes, writes fail with EPIPE
//   UDP, local     sockets of other types and families: ENOSYS, as before
//
// The embedder's side (Loopback.connect) is a LoopbackConnection, whose
// callbacks run from a microtask, never inside the module's call. A worker
// that runs the module (web-worker.mjs) relays connections to its page
// through WorkerLoopback.

import { E, FT, POLL, KIND, Desc } from './kernel.mjs';

const SOCK_STREAM = 1;
const EPHEMERAL = 49152;
const SO = { ERROR: 1, TYPE: 7, ACCEPTCONN: 8, SNDBUF: 5, RCVBUF: 6, V6ONLY: 14 };

const isWildcard = (a) => a.address === '0.0.0.0' || a.address === '::';
const isLoopback = (a) => (a.family === 'inet' ? /^127\./.test(a.address)
  : a.address === '::1' || /^::ffff:127\./i.test(a.address));
const loopbackOf = (family) => (family === 'inet6' ? '::1' : '127.0.0.1');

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
}

// An endpoint receives from its peer: receive(u8) (its own copy), ended()
// (the peer will write no more), closed() (the peer is gone).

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
    this.soError = 0;
    this.opts = {};
  }
  receive(u8) { if (!this.peerGone) { this.inbox.push(u8); this.k.notify(); } }
  ended() { this.eof = true; this.k.notify(); }
  closed() { this.eof = true; this.peerGone = true; this.k.notify(); }

  bind(addr) {
    if (this.state !== 'new') return -E.INVAL;
    if (addr.family !== this.family) return -E.AFNOSUPPORT;
    if (!isLoopback(addr) && !isWildcard(addr)) return -E.ADDRNOTAVAIL;
    const port = addr.port === 0 ? this.net.freePort(this.family) : addr.port;
    if (port === 0 || this.net.inUse(this.family, port, this)) return -E.ADDRINUSE;
    this.local = { family: this.family, address: addr.address, port };
    this.net.bound.add(this);
    this.state = 'bound';
    return 0;
  }
  listen() {
    if (this.state === 'listening') return 0;
    if (this.state === 'new') {
      const r = this.bind({ family: this.family, address: this.family === 'inet6' ? '::' : '0.0.0.0', port: 0 });
      if (r < 0) return r;
    }
    if (this.state !== 'bound') return -E.INVAL;
    this.state = 'listening';
    return 0;
  }
  // A connection to this listener from `peer` at `remote`; returns the
  // module's end, queued for accept.
  arrive(peer, remote) {
    const s = new LoopSocket(this.net, this.k, this.family);
    s.state = 'connected';
    s.local = { family: this.family, address: isWildcard(this.local) ? loopbackOf(remote.family) : this.local.address,
      port: this.local.port };
    s.remote = remote;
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
    if (!isLoopback(addr) && !isWildcard(addr)) return -E.NETUNREACH;
    if (this.state === 'new') {
      const port = this.net.freePort(this.family);
      if (port === 0) return -E.ADDRNOTAVAIL;
      this.local = { family: this.family, address: loopbackOf(this.family), port };
      this.net.bound.add(this);
    }
    const target = { family: this.family, address: isWildcard(addr) ? loopbackOf(this.family) : addr.address, port: addr.port };
    const listener = this.net.listener(target);
    this.state = 'connecting';
    queueMicrotask(() => {
      if (this.state !== 'connecting') return;
      if (listener === null || listener.state !== 'listening') {
        this.state = 'failed';
        this.soError = E.CONNREFUSED;
      } else {
        this.peer = listener.arrive(this, { family: this.family, address: this.local.address, port: this.local.port });
        this.remote = target;
        this.state = 'connected';
      }
      this.k.notify();
    });
    return -E.INPROGRESS;
  }
  read(u8) {
    if (!this.canRead) return -E.BADF;
    if (this.inbox.size > 0) return this.inbox.take(u8);
    if (this.eof) return 0;
    if (this.state === 'connected') return -E.AGAIN;
    return -E.NOTCONN;
  }
  write(u8) {
    if (!this.canWrite) return -E.BADF;
    if (this.state !== 'connected') return this.state === 'failed' ? -E.PIPE : -E.NOTCONN;
    if (this.writeEnded || this.peerGone) return -E.PIPE;
    this.peer.receive(u8.slice());
    return u8.length;
  }
  poll(interest = POLL.IN | POLL.OUT) {
    switch (this.state) {
      case 'listening': return this.acceptq.length > 0 ? POLL.IN : 0;
      case 'failed': return POLL.OUT | POLL.ERR;
      case 'connected': {
        let bits = 0;
        if (this.canRead && (interest & POLL.IN) && (this.inbox.size > 0 || this.eof)) bits |= POLL.IN;
        if (this.canWrite && !this.writeEnded && !this.peerGone) bits |= POLL.OUT;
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
      const peer = this.peer;
      queueMicrotask(() => peer.ended());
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
    if (opt === SO.SNDBUF || opt === SO.RCVBUF) return this.opts[opt] ?? 65536;
    return this.opts[opt] ?? 0;
  }
  release() {
    this.net.bound.delete(this);
    const peer = this.peer;
    if (this.state === 'connected' && peer !== null) {
      const ended = this.writeEnded;
      queueMicrotask(() => { if (!ended) peer.ended(); peer.closed(); });
    }
    this.state = 'closed';
    for (const s of this.acceptq.splice(0)) s.release();
  }
}

// The embedder's side of a connection to a listening socket of the module.
//   write(u8)   sends a copy of u8; false once this side has ended
//   end()       sends end of file (the module reads 0); reading goes on
//   close()     ends and drops what arrives afterwards
// Callbacks: ondata(u8), onend() (the module shut down writing or closed),
// onclose() (the module closed its socket). `local` and `remote` are the
// addresses as the module sees them (remote is the listener's).
export class LoopbackConnection {
  constructor({ ondata = () => {}, onend = () => {}, onclose = () => {} }) {
    this.ondata = ondata;
    this.onend = onend;
    this.onclose = onclose;
    this.peer = null;
    this.local = null;
    this.remote = null;
    this.ending = false;
    this.done = false;
    this.gotEnd = false;
  }
  receive(u8) { if (!this.done) queueMicrotask(() => { if (!this.done) this.ondata(u8); }); }
  ended() {
    if (this.gotEnd) return;
    this.gotEnd = true;
    queueMicrotask(() => { if (!this.done) this.onend(); });
  }
  closed() {
    this.ended();
    queueMicrotask(() => { if (!this.done) { this.done = true; this.ending = true; this.onclose(); } });
  }
  write(u8) {
    if (this.ending) return false;
    this.peer.receive(u8.slice());
    return true;
  }
  end() {
    if (this.ending) return;
    this.ending = true;
    this.peer.ended();
  }
  close() {
    if (this.done) return;
    this.end();
    this.done = true;
    this.peer.closed();
  }
}

export class Loopback {
  constructor() {
    this.bound = new Set();
    this.next = EPHEMERAL;
    this.connections = new Set();
  }
  // A port of `family` no socket but `except` holds, wildcard and specific
  // addresses alike.
  inUse(family, port, except = null) {
    for (const s of this.bound) if (s !== except && s.family === family && s.local?.port === port) return true;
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
  // The listening socket a connection to `target` reaches, or null: one of
  // its family on its port, bound to its address or a wildcard; an inet6
  // wildcard listener without IPV6_V6ONLY also takes inet connections.
  listener(target) {
    let fallback = null;
    for (const s of this.bound) {
      if (s.state !== 'listening' || s.local.port !== target.port) continue;
      if (s.family === target.family && (isWildcard(s.local) || s.local.address === target.address)) return s;
      if (s.family === 'inet6' && target.family === 'inet' && s.local.address === '::' && !s.opts[SO.V6ONLY]) fallback = s;
    }
    return fallback;
  }
  // sys.socket: TCP sockets of the inet families; anything else ENOSYS.
  socket(kernel, family, type) {
    if (type !== SOCK_STREAM || (family !== 'inet' && family !== 'inet6')) return -E.NOSYS;
    return new LoopSocket(this, kernel, family);
  }
  // A connection from the embedder to the module's listener on `port`
  // (`address`, default 127.0.0.1, a loopback address). Throws an Error
  // with code 'ECONNREFUSED' when nothing listens there.
  connect(port, { address = '127.0.0.1', ...callbacks } = {}) {
    const family = address.includes(':') ? 'inet6' : 'inet';
    const target = { family, address, port };
    const listener = isLoopback(target) ? this.listener(target) : null;
    if (listener === null) {
      const e = new Error(`connect ECONNREFUSED ${address}:${port}`);
      e.code = 'ECONNREFUSED';
      throw e;
    }
    const c = new LoopbackConnection(callbacks);
    c.local = { family, address, port: this.freePort(family) };
    c.remote = { family, address, port };
    c.peer = listener.arrive(c, c.local);
    this.connections.add(c);
    const onclose = c.onclose;
    c.onclose = () => { this.connections.delete(c); onclose(); };
    const close = c.close.bind(c);
    c.close = () => { this.connections.delete(c); close(); };
    return c;
  }
  // Ends every embedder connection (the module's sockets close with its
  // kernel).
  dispose() {
    for (const c of [...this.connections]) c.close();
  }
}

// The page's side of connections that a worker running the module
// (web-worker.mjs) relays: connect(port, {address, ondata, onend,
// onclose}) resolves to an object with write, end and close as
// LoopbackConnection's, or rejects as Loopback.connect throws.
export class WorkerLoopback {
  constructor(worker) {
    this.worker = worker;
    this.next = 1;
    this.open = new Map();
    worker.addEventListener('message', (e) => {
      const m = e.data;
      if (m?.type !== 'loopback') return;
      const c = this.open.get(m.id);
      if (c === undefined) return;
      if (m.op === 'connected') c.connected(m);
      else if (m.op === 'refused') { this.open.delete(m.id); c.refused(m.message); }
      else if (m.op === 'data') c.ondata(m.bytes);
      else if (m.op === 'end') c.onend();
      else if (m.op === 'close') { this.open.delete(m.id); c.onclose(); }
    });
  }
  connect(port, { address = '127.0.0.1', ondata = () => {}, onend = () => {}, onclose = () => {} } = {}) {
    const id = this.next++;
    const post = (m) => this.worker.postMessage({ type: 'loopback', id, ...m }, m.bytes ? [m.bytes.buffer] : []);
    return new Promise((resolve, reject) => {
      const conn = {
        local: null, remote: null,
        write(u8) { post({ op: 'data', bytes: u8.slice() }); return true; },
        end() { post({ op: 'end' }); },
        close: () => { this.open.delete(id); post({ op: 'close' }); },
      };
      this.open.set(id, {
        ondata, onend, onclose,
        connected(m) { conn.local = m.local; conn.remote = m.remote; resolve(conn); },
        refused(message) { const e = new Error(message); e.code = 'ECONNREFUSED'; reject(e); },
      });
      post({ op: 'connect', port, address });
    });
  }
}

// The worker's side of WorkerLoopback: handles a {type: 'loopback'}
// message from the page with the module's Loopback `net`; `post` sends a
// message to the page.
export function relayLoopback(net, open, m, post) {
  const reply = (r) => post({ type: 'loopback', id: m.id, ...r });
  if (m.op === 'connect') {
    try {
      const c = net.connect(m.port, {
        address: m.address,
        ondata: (bytes) => reply({ op: 'data', bytes }),
        onend: () => reply({ op: 'end' }),
        onclose: () => { open.delete(m.id); reply({ op: 'close' }); },
      });
      open.set(m.id, c);
      reply({ op: 'connected', local: c.local, remote: c.remote });
    } catch (e) {
      reply({ op: 'refused', message: e.message });
    }
    return;
  }
  const c = open.get(m.id);
  if (c === undefined) return;
  if (m.op === 'data') c.write(m.bytes);
  else if (m.op === 'end') c.end();
  else if (m.op === 'close') { open.delete(m.id); c.close(); }
}
