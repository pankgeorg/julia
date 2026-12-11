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
sys.dispose();
console.log(bad === 0 ? 'loopback check: ok' : `loopback check: ${bad} FAILED`);
process.exitCode = bad === 0 ? 0 : 1;
