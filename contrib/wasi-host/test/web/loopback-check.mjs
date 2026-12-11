// This file is a part of Julia. License is MIT: https://julialang.org/license

// Loopback TCP of the web host (loopback.mjs) at the descriptor level: the
// module's sockets, the embedder's connections, and their relay between a
// page and a worker.
//   node loopback-check.mjs
import { webSystem } from '../../web.mjs';
import { MemFS } from '../../memfs.mjs';
import { Kernel, E, POLL } from '../../kernel.mjs';
import { WorkerLoopback, relayLoopback } from '../../loopback.mjs';

let bad = 0;
const check = (what, ok, detail = '') => {
  if (!ok) bad++;
  console.log(`${ok ? 'ok  ' : 'FAIL'} ${what}${ok ? '' : ` ${detail}`}`);
};
const tick = () => new Promise((r) => setTimeout(r, 0));
const enc = (s) => new TextEncoder().encode(s);
const dec = (u8) => new TextDecoder().decode(u8);
const readAll = (d) => { const b = new Uint8Array(256); const n = d.read(b); return n < 0 ? n : dec(b.subarray(0, n)); };

const sys = webSystem({ fs: new MemFS({ uid: 0, gid: 0 }) });
const k = new Kernel();

// A listener and an embedder connection.
const srv = sys.socket(k, 'inet', 1);
check('bind 127.0.0.1:0', srv.bind({ family: 'inet', address: '127.0.0.1', port: 0 }) === 0);
const port = srv.sockname().port;
check('ephemeral port', port >= 49152, port);
check('listen', srv.listen() === 0);
check('accept with nothing queued is EAGAIN', srv.accept() === -E.AGAIN);
const got = [];
let ended = 0, closed = 0;
const conn = sys.connect(port, { ondata: (u8) => got.push(dec(u8)), onend: () => ended++, onclose: () => closed++ });
check('listener readable after connect', (srv.poll() & POLL.IN) !== 0);
const a = srv.accept();
check('accepted', typeof a === 'object' && a.peername().port === conn.local.port, a);
conn.write(enc('GET / HTTP/1.1\r\n\r\n'));
check('module reads what the embedder wrote', readAll(a) === 'GET / HTTP/1.1\r\n\r\n');
check('then EAGAIN', a.read(new Uint8Array(8)) === -E.AGAIN);
check('module writes', a.write(enc('HTTP/1.1 200 OK\r\n')) === 17);
check('nothing delivered inside the module\'s call', got.length === 0);
await tick();
check('embedder receives', got.join('') === 'HTTP/1.1 200 OK\r\n', got);
conn.end();
check('module reads end of file after end()', a.read(new Uint8Array(8)) === 0);
check('module can still write after the peer ended', a.write(enc('x')) === 1);
a.shutdown(2);
await tick();
check('embedder sees end after shutdown', ended === 1 && got.join('').endsWith('x'), `${ended}`);
check('write after shutdown is EPIPE', a.write(enc('y')) === -E.PIPE);
k.ref(a); k.unref(a);
await tick();
check('embedder sees close after the module closes', closed === 1, closed);

// Refused, unreachable, in use, other types.
let code = null;
try { sys.connect(port + 1); } catch (e) { code = e.code; }
check('embedder connect to a port nobody listens on: ECONNREFUSED', code === 'ECONNREFUSED', code);
const c1 = sys.socket(k, 'inet', 1);
check('connect to a non-loopback address: ENETUNREACH', c1.connect({ family: 'inet', address: '192.0.2.1', port: 80 }) === -E.NETUNREACH);
const c2 = sys.socket(k, 'inet', 1);
check('bind a non-loopback address: EADDRNOTAVAIL', c2.bind({ family: 'inet', address: '10.0.0.1', port: 0 }) === -E.ADDRNOTAVAIL);
check('bind a port in use: EADDRINUSE', c2.bind({ family: 'inet', address: '0.0.0.0', port }) === -E.ADDRINUSE);
check('UDP: ENOSYS', sys.socket(k, 'inet', 2) === -E.NOSYS);
check('local: ENOSYS', sys.socket(k, 'local', 1) === -E.NOSYS);

// Module to module.
const c3 = sys.socket(k, 'inet', 1);
check('connect to a listener: EINPROGRESS', c3.connect({ family: 'inet', address: '127.0.0.1', port }) === -E.INPROGRESS);
await tick();
check('connected: writable, SO_ERROR 0', (c3.poll() & POLL.OUT) !== 0 && c3.getopt(1) === 0);
const b = srv.accept();
c3.write(enc('ping'));
check('module to module bytes', readAll(b) === 'ping');
b.write(enc('pong'));
check('and back', readAll(c3) === 'pong');
k.ref(b); k.unref(b);
await tick();
check('peer closed: end of file, then EPIPE', c3.read(new Uint8Array(4)) === 0 && c3.write(enc('z')) === -E.PIPE);
const c4 = sys.socket(k, 'inet', 1);
c4.connect({ family: 'inet', address: '127.0.0.1', port: port + 1 });
await tick();
check('connect to a closed port: error, SO_ERROR ECONNREFUSED', (c4.poll() & POLL.ERR) !== 0 && c4.getopt(1) === E.CONNREFUSED);

// An inet6 wildcard listener takes inet connections unless IPV6_V6ONLY.
const s6 = sys.socket(k, 'inet6', 1);
s6.bind({ family: 'inet6', address: '::', port: 0 });
s6.listen();
const c6 = sys.connect(s6.sockname().port, {});
check('inet6 wildcard listener accepts an inet connection', typeof s6.accept() === 'object');
c6.close();
k.ref(srv); k.unref(srv);
code = null;
try { sys.connect(port); } catch (e) { code = e.code; }
check('closed listener refuses', code === 'ECONNREFUSED', code);

// The relay between a page and a worker, over a message channel.
const srv2 = sys.socket(k, 'inet', 1);
srv2.bind({ family: 'inet', address: '127.0.0.1', port: 0 });
srv2.listen();
const { port1, port2 } = new MessageChannel();
const open = new Map();
port2.onmessage = (e) => relayLoopback(sys.loopback, open, e.data, (r) => port2.postMessage(r));
const page = new WorkerLoopback({ addEventListener: (t, f) => port1.addEventListener(t, f), postMessage: (m, t) => port1.postMessage(m, t) });
port1.start();
const relayed = [];
let relayClosed = false;
const rc = await page.connect(srv2.sockname().port, { ondata: (u8) => relayed.push(dec(u8)), onclose: () => { relayClosed = true; } });
await tick();
const d = srv2.accept();
rc.write(enc('over the relay'));
await tick(); await tick();
check('relayed to the module', readAll(d) === 'over the relay');
d.write(enc('back over'));
k.ref(d); k.unref(d);
for (let i = 0; i < 5; i++) await tick();
check('relayed to the page, then closed', relayed.join('') === 'back over' && relayClosed, `${relayed} ${relayClosed}`);
let refused = null;
await page.connect(1).catch((e) => { refused = e.code; });
check('relay refuses a port nobody listens on', refused === 'ECONNREFUSED', refused);
port1.close();

// Everything below holds for an implementation whose constants are these.
const WINDOW = 1 << 18;
const CHUNK = 1 << 16;
const settle = async (n = 10) => { for (let i = 0; i < n; i++) await tick(); };
const codeOf = (f) => { try { return `returned ${f()}`; } catch (e) { return e.code ?? e.message; } };
const listener = (family = 'inet', address = '127.0.0.1', backlog) => {
  const s = sys.socket(k, family, 1);
  s.bind({ family, address, port: 0 });
  s.listen(backlog);
  return s;
};
const pair = async (l) => {
  const c = sys.socket(k, l.family, 1);
  c.connect({ family: l.family, address: l.family === 'inet6' ? '::1' : '127.0.0.1', port: l.sockname().port });
  await tick();
  return [c, l.accept()];
};
const big = new Uint8Array(1 << 20);
const section = async (name, f) => { try { await f(); } catch (e) { check(`${name}: runs to the end`, false, e.message); } };

// Bounded buffering: a stalled reader.
const L = listener();
const lport = L.sockname().port;
await section('bounded: module to module', async () => {
  const [w, r] = await pair(L);
  let taken = 0, n = 0;
  for (let i = 0; i < 8 && (n = w.write(big)) > 0; i++) taken += n;
  check('stalled reader: a writer takes WINDOW bytes, then EAGAIN', taken === WINDOW && n === -E.AGAIN, `${taken} ${n}`);
  check('and is not writable', (w.poll(POLL.OUT) & POLL.OUT) === 0);
  let woke = false;
  k.changed().then(() => { woke = true; });
  r.read(new Uint8Array(1000));
  await tick();
  check('a read wakes the writer, which is writable again', woke && (w.poll(POLL.OUT) & POLL.OUT) !== 0);
  check('a partial write takes what fits', w.write(big) === 1000);
  check('a write in blocking mode is taken whole', w.write(new Uint8Array(10), true) === 10);
  check('a zero-byte write takes nothing', w.write(new Uint8Array(0)) === 0 && r.nread() === WINDOW + 10, r.nread());
});
await section('bounded: embedder', async () => {
  let drains = 0;
  const c = sys.connect(lport, { ondrain: () => drains++ });
  const s = L.accept();
  check('embedder write takes at most WINDOW bytes', c.write(big) === WINDOW && c.space === 0);
  check('then nothing', c.write(big) === 0);
  s.read(new Uint8Array(4096));
  await tick();
  check('a module read calls ondrain and makes room', drains === 1 && c.space === 4096, `${drains} ${c.space}`);
  const got = [];
  const c2 = sys.connect(lport, { ondata: (u8) => got.push(u8) });
  const s2 = L.accept();
  c2.pause();
  let taken = 0, n = 0;
  for (let i = 0; i < 8; i++) { n = s2.write(big); if (n < 0) break; taken += n; await tick(); }
  check('paused embedder: the module takes WINDOW bytes, then EAGAIN', taken === WINDOW && n === -E.AGAIN && got.length === 0, `${taken} ${n}`);
  c2.resume();
  await tick();
  const sum = got.reduce((t, u) => t + u.length, 0);
  check('resumed: delivered in chunks of at most 64 KiB, writable again',
    sum === WINDOW && got.every((u) => u.length <= CHUNK) && (s2.poll(POLL.OUT) & POLL.OUT) !== 0, sum);
  c.close(); c2.close();
});
await section('bounded: backlog', async () => {
  const B = listener('inet', '127.0.0.1', 1);
  const bport = B.sockname().port;
  sys.connect(bport); sys.connect(bport);
  check('backlog 1: a third connection waiting to be accepted is refused', codeOf(() => sys.connect(bport)) === 'ECONNREFUSED');
  const g = sys.socket(k, 'inet', 1);
  g.connect({ family: 'inet', address: '127.0.0.1', port: bport });
  await tick();
  check('and a module connect gets SO_ERROR ECONNREFUSED', g.getopt(1) === E.CONNREFUSED);
  B.accept();
  check('after an accept there is room again', typeof sys.connect(bport) === 'object');
  k.ref(B); k.unref(B);
});
await section('bounded: relay', async () => {
  const out = [];
  const open = new Map();
  relayLoopback(sys.loopback, open, { type: 'loopback', id: 1000, op: 'connect', port: lport }, (r) => out.push(r));
  const s = L.accept();
  let written = 0;
  for (let i = 0; i < 16; i++) { const n = s.write(big); if (n > 0) written += n; await tick(); }
  const sent = () => out.filter((r) => r.op === 'data').reduce((t, r) => t + r.bytes.length, 0);
  const inFlight = sent();
  check('relay: at most WINDOW bytes in messages the page has not acknowledged', inFlight > 0 && inFlight <= WINDOW, inFlight);
  check('and the module is held at two windows', written <= 2 * WINDOW && s.write(big) === -E.AGAIN, written);
  relayLoopback(sys.loopback, open, { type: 'loopback', id: 1000, op: 'ack', n: inFlight }, (r) => out.push(r));
  await tick();
  check('an acknowledgement lets more through', sent() > inFlight, sent());
  relayLoopback(sys.loopback, open, { type: 'loopback', id: 1000, op: 'close' }, () => {});
});

// Terminal readiness.
await section('terminal: peer closed', async () => {
  const [A, Bs] = await pair(L);
  A.write(enc('last words'));
  k.ref(A); k.unref(A);
  check('a write right after the peer closed fails with EPIPE', Bs.write(enc('x')) === -E.PIPE);
  await tick();
  check('peer closed with input unread: a writer is not left waiting', (Bs.poll(POLL.OUT) & POLL.OUT) !== 0);
  check('the input stays readable, then end of file, then hangup',
    readAll(Bs) === 'last words' && Bs.read(new Uint8Array(4)) === 0 && (Bs.poll() & POLL.HUP) !== 0);
  k.ref(Bs); k.unref(Bs);
});
await section('terminal: waiter', async () => {
  const c = sys.connect(lport);
  const s = L.accept();
  let woke = false;
  k.changed().then(() => { woke = true; });
  c.write(enc('x'));
  await tick();
  check('a waiter from before data arrives is woken', woke && readAll(s) === 'x');
  c.close();
});
await section('terminal: listener closed', async () => {
  const P = listener();
  const pport = P.sockname().port;
  const g = sys.socket(k, 'inet', 1);
  g.connect({ family: 'inet', address: '127.0.0.1', port: pport });
  await tick();
  let ends = 0, closes = 0;
  const e = sys.connect(pport, { onend: () => ends++, onclose: () => closes++ });
  k.ref(P); k.unref(P);
  check('listener closed: a pending module peer sees end of file and EPIPE at once',
    g.read(new Uint8Array(4)) === 0 && g.write(enc('x')) === -E.PIPE);
  await tick();
  check('a pending embedder peer sees end and close once', ends === 1 && closes === 1, `${ends} ${closes}`);
  check('and its write fails with EPIPE', codeOf(() => e.write(enc('x'))) === 'EPIPE');
});

// Validation at the worker boundary.
await section('validation: worker', async () => {
  const out = [];
  const open = new Map();
  const send = (m) => relayLoopback(sys.loopback, open, { type: 'loopback', ...m }, (r) => out.push(r));
  send({ id: 2000, op: 'connect', port: lport });
  const s = L.accept();
  const bad = [
    { id: 2000, op: 'data', bytes: [104, 105] }, { id: 2000, op: 'data', bytes: 'hi' },
    { id: 2000, op: 'data', bytes: new Uint8Array(0) }, { id: 2000, op: 'data', bytes: new Uint8Array(WINDOW + 1) },
    { id: 2000, op: 'ack', n: -1 }, { id: 2000, op: 'ack', n: 5 }, { id: 2000, op: 'frob' },
    { id: 2000, op: 'connect', port: lport }, { id: 2001, op: 'connect', port: 'x' },
    { id: 2002, op: 'connect', port: 70000 }, { id: 2003, op: 'connect', port: lport, address: 'localhost' },
  ];
  const answers = bad.map((m) => { const before = out.length; send(m); return out.length === before + 1 && out.at(-1).op === 'invalid' && out.at(-1).id === m.id; });
  check('each malformed message is answered invalid', answers.every(Boolean), answers);
  let state;
  try { state = s.nread() === 0 && s.read(new Uint8Array(4)) === -E.AGAIN && open.size === 1 && L.acceptq.length === 0; } catch (e) { state = e.message; }
  check('and changes nothing', state === true, state);
  const before = out.length;
  send({ id: 'x', op: 'close' }); send({ id: 1.5, op: 'close' }); send({ id: 0, op: 'close' });
  check('a message without a stream id gets no answer', out.length === before && open.size === 1);
  send({ id: 2000, op: 'data', bytes: enc('ok') });
  check('the stream still works', readAll(s) === 'ok');
  send({ id: 2000, op: 'close' });
});
const fakeWorker = () => {
  const listeners = [];
  return {
    posted: [],
    addEventListener: (t, f) => { if (t === 'message') listeners.push(f); },
    postMessage(m) { this.posted.push(m); },
    emit: (data) => { for (const f of listeners) f({ data }); },
  };
};
const race = (p, ms = 50) => Promise.race([p.then(() => 'resolved', (e) => e.code), new Promise((r) => setTimeout(() => r('pending'), ms))]);
await section('validation: page', async () => {
  const fw = fakeWorker();
  const wl = new WorkerLoopback(fw);
  const pageGot = [];
  const pending = wl.connect(80, { ondata: (u8) => pageGot.push(u8) });
  const id = fw.posted[0].id;
  const ep = (port) => ({ family: 'inet', address: '127.0.0.1', port });
  fw.emit({ type: 'loopback', id, op: 'connected', local: { family: 'inet', address: 'nowhere', port: 1 }, remote: ep(80) });
  check('the page ignores a malformed connected message', await race(pending) === 'pending');
  fw.emit({ type: 'loopback', id, op: 'connected', local: ep(50000), remote: ep(80) });
  const conn = await pending;
  fw.emit({ type: 'loopback', id, op: 'data', bytes: [1, 2, 3] });
  fw.emit({ type: 'loopback', id, op: 'data', bytes: 'abc' });
  fw.emit({ type: 'loopback', id, op: 'data', bytes: new Uint8Array(CHUNK + 1) });
  fw.emit({ type: 'loopback', id, op: 'ack', n: 10 });
  check('and malformed data and acknowledgements', pageGot.length === 0 && conn.space === WINDOW, `${pageGot.length} ${conn.space}`);
  fw.emit({ type: 'loopback', id, op: 'data', bytes: enc('fine') });
  check('then takes well-formed data and acknowledges it',
    pageGot.length === 1 && dec(pageGot[0]) === 'fine' && fw.posted.at(-1).op === 'ack' && fw.posted.at(-1).n === 4);
  check('page write takes at most its window', conn.write(big) === WINDOW && conn.write(big) === 0);
  wl.dispose();
});

// Stream ids, and write after end or close.
await section('stream ids', async () => {
  const S = listener();
  const sport = S.sockname().port;
  const { port1: p1, port2: p2 } = new MessageChannel();
  const wopen = new Map();
  p2.onmessage = (e) => relayLoopback(sys.loopback, wopen, e.data, (r) => p2.postMessage(r, r.bytes ? [r.bytes.buffer] : []));
  const adapter = () => ({ addEventListener: (t, f) => p1.addEventListener(t, f), postMessage: (m, t) => p1.postMessage(m, t) });
  const w1 = new WorkerLoopback(adapter());
  const w2 = new WorkerLoopback(adapter());
  p1.start();
  const g1 = [], g2 = [];
  const [r1, r2] = await Promise.all([w1.connect(sport, { ondata: (u8) => g1.push(dec(u8)) }), w2.connect(sport, { ondata: (u8) => g2.push(dec(u8)) })]);
  await settle();
  const m1 = S.accept(), m2 = S.accept();
  const backing = new Uint8Array(16).fill(7);
  backing.set(enc('one'), 2);
  r1.write(backing.subarray(2, 5));
  r2.write(enc('two'));
  await settle();
  check('two wrappers of one worker: two streams', typeof m1 === 'object' && typeof m2 === 'object' && readAll(m1) === 'one' && readAll(m2) === 'two');
  check('a subview is sent as itself and its buffer stays usable', backing.byteLength === 16 && backing[0] === 7);
  m1.write(enc('to one')); m2.write(enc('to two'));
  await settle();
  check('each page connection receives only its own', g1.join('') === 'to one' && g2.join('') === 'to two', `${g1} ${g2}`);
  r1.end();
  r2.close();
  const direct1 = sys.connect(sport), direct2 = sys.connect(sport);
  direct1.end();
  direct2.close();
  const codes = [r1, r2, direct1, direct2].map((c) => codeOf(() => c.write(enc('x'))));
  check('write after end or close throws EPIPE through either wrapper', codes.every((c) => c === 'EPIPE'), codes);
  await settle();
  p1.close();
  k.ref(S); k.unref(S);
});

// Teardown: the module ends with connections open.
await section('teardown', async () => {
  const sys2 = webSystem({ fs: new MemFS({ uid: 0, gid: 0 }) });
  const k2 = new Kernel();
  const T = sys2.socket(k2, 'inet', 1);
  T.bind({ family: 'inet', address: '127.0.0.1', port: 0 });
  T.listen();
  k2.alloc(T);
  const tport = T.sockname().port;
  const ev = [];
  sys2.connect(tport, { ondata: (u8) => ev.push(dec(u8)), onend: () => ev.push('end'), onclose: () => ev.push('close') });
  const acc = T.accept();
  k2.alloc(acc);
  acc.write(enc('bye'));
  const { port1: q1, port2: q2 } = new MessageChannel();
  const topen = new Map();
  q2.onmessage = (e) => relayLoopback(sys2.loopback, topen, e.data, (r) => q2.postMessage(r, r.bytes ? [r.bytes.buffer] : []));
  const wl = new WorkerLoopback({ addEventListener: (t, f) => q1.addEventListener(t, f), postMessage: (m, t) => q1.postMessage(m, t) });
  q1.start();
  const rev = [];
  await wl.connect(tport, { onend: () => rev.push('end'), onclose: () => rev.push('close') });
  await settle();
  k2.alloc(T.accept());
  const fw = fakeWorker();
  const fwl = new WorkerLoopback(fw);
  const pend = fwl.connect(1);
  k2.closeAll();
  sys2.dispose();
  await settle();
  check('module exit: an embedder connection gets what was sent, then end and close, once', ev.join(',') === 'bye,end,close', ev);
  check('a relayed connection is settled on the page', rev.join(',') === 'end,close' && topen.size === 0, rev);
  fw.emit({ type: 'exit', code: 0 });
  check('the worker\'s exit settles a pending connect', await race(pend) === 'ECONNREFUSED');
  check('and refuses later ones', await race(fwl.connect(1)) === 'ECONNREFUSED');
  q1.close();
});

// Addresses.
await section('addresses', async () => {
  const s6 = listener('inet6', '::');
  const e6 = sys.connect(s6.sockname().port, { address: '127.0.0.1' });
  const a6 = s6.accept();
  const ln = a6.sockname(), pn = a6.peername();
  check('inet peer of an inet6 wildcard listener: local address IPv4-mapped', ln.family === 'inet6' && ln.address === '::ffff:127.0.0.1', JSON.stringify(ln));
  check('and peer address IPv4-mapped', pn.family === 'inet6' && pn.address === '::ffff:127.0.0.1' && pn.port === e6.local.port, JSON.stringify(pn));
  const W = listener('inet', '0.0.0.0');
  const wport = W.sockname().port;
  sys.connect(wport, { address: '127.0.0.5' });
  check('wildcard accept: local address is the one dialed', W.accept().sockname().address === '127.0.0.5');
  const gb = sys.socket(k, 'inet', 1);
  gb.bind({ family: 'inet', address: '0.0.0.0', port: 0 });
  gb.connect({ family: 'inet', address: '127.0.0.1', port: wport });
  await tick();
  const ga = W.accept();
  check('a client bound to a wildcard connects from a loopback address',
    gb.sockname().address === '127.0.0.1' && ga.peername().address === '127.0.0.1' && ga.peername().port === gb.sockname().port, JSON.stringify(gb.sockname()));
  const [c61, a61] = await pair(listener('inet6', '::1'));
  check('inet6 loopback at both ends', a61.sockname().address === '::1' && a61.peername().address === '::1' && c61.peername().address === '::1' && c61.sockname().address === '::1');
  const v6o = sys.socket(k, 'inet6', 1);
  v6o.setopt(14, 1);
  v6o.bind({ family: 'inet6', address: '::', port: 0 });
  v6o.listen();
  check('an IPV6_V6ONLY wildcard listener refuses an inet peer', codeOf(() => sys.connect(v6o.sockname().port, { address: '127.0.0.1' })) === 'ECONNREFUSED');
  const d6 = sys.socket(k, 'inet6', 1);
  d6.connect({ family: 'inet6', address: '::ffff:127.0.0.1', port: wport });
  await tick();
  const ad = W.accept();
  check('an inet6 client reaches an inet listener through an IPv4-mapped address',
    d6.getopt(1) === 0 && typeof ad === 'object' && ad.peername().family === 'inet' && ad.peername().address === '127.0.0.1'
    && d6.peername().address === '::ffff:127.0.0.1' && d6.sockname().address === '::ffff:127.0.0.1');
  const d6o = sys.socket(k, 'inet6', 1);
  d6o.setopt(14, 1);
  check('an IPV6_V6ONLY client cannot', d6o.connect({ family: 'inet6', address: '::ffff:127.0.0.1', port: wport }) === -E.NETUNREACH);
  const pr = sys.connect(wport);
  const P = pr.local.port;
  sys.loopback.next = P;
  check('a live embedder connection\'s port is not handed out again', sys.connect(wport).local.port !== P);
  check('nor bound', sys.socket(k, 'inet', 1).bind({ family: 'inet', address: '127.0.0.1', port: P }) === -E.ADDRINUSE);
  pr.close();
  await tick();
  check('and is free once it closed', sys.socket(k, 'inet', 1).bind({ family: 'inet', address: '127.0.0.1', port: P }) === 0);
  check('an address that is not one is refused', codeOf(() => sys.connect(wport, { address: '127.1' })) === 'EINVAL'
    && codeOf(() => sys.connect(wport, { address: '10.0.0.1' })) === 'ENETUNREACH');
});

sys.dispose();
console.log(bad === 0 ? 'loopback check: ok' : `loopback check: ${bad} FAILED`);
process.exitCode = bad === 0 ? 0 : 1;
