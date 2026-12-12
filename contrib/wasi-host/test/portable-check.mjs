// This file is a part of Julia. License is MIT: https://julialang.org/license

// Checks that kernel.mjs, wasi.mjs, http.mjs and uv.mjs can run on a JavaScript host
// other than Node, such as a browser, given the services listed below (the
// `sys` object), in two ways:
//
// - A scan of the source: imports are only of each other, and no Node
//   global, global object (globalThis, self, window), eval, Function or
//   escaped identifier appears; the `sys.*`, `sys.fs.*` and descriptor
//   methods named in the source are those listed. It reads names as they
//   are written: it does not see a name computed at run time.
// - A load: the modules are linked in a fresh realm (node:vm) whose
//   global object has only ECMAScript's and WebAssembly's globals and
//   ALLOWED, with a linker that refuses any other module, and their
//   preview1 and libuv imports are called on a host whose `sys` refuses
//   every service not listed. This proves the paths it exercises, not
//   every path.
//
//   node --experimental-vm-modules portable-check.mjs HOSTDIR

import fs, { readFileSync } from 'node:fs';
import os from 'node:os';
import vm from 'node:vm';
import process from 'node:process';

const PORTABLE = ['kernel.mjs', 'wasi.mjs', 'http.mjs', 'uv.mjs'];

// The services, `sys.NAME`. Asynchronous ones report through callbacks;
// errors are -errno with the values of kernel.mjs (E).
export const SERVICES = {
  realtimeNs: 'optional wall clock, BigInt nanoseconds; defaults to Date.now',
  monotonicNs: 'monotonic clock, BigInt nanoseconds',
  cpuNs: 'process CPU time, BigInt nanoseconds',
  advanceClock: 'optional advance of the logical clock to a monotonic deadline, BigInt nanoseconds',
  randomFill: 'optional in-place byte fill; defaults to crypto.getRandomValues',
  setImmediate: 'run a callback after pending host events',
  clearImmediate: 'cancel a callback setImmediate scheduled',
  sleepSync: 'block the thread for ms milliseconds (Atomics.wait); optional: without it, a clock-only poll_oneoff from a plain call fails',
  identity: '{uid, gid} of the files the module creates',
  interfaces: 'network interfaces: [{name, index, internal, mac, family, address, netmask, scopeid}]',
  fetch: 'optional Fetch service for browser HTTP requests',
  fs: 'synchronous file system with the Node fs signatures listed in FS',
  openSearchDirectory: 'optional open of a searchable directory without requiring read access (path) -> native fd',
  openDirectoryFd: 'optional open of the directory held at a native fd (fd, flags) -> native fd',
  directoryPath: 'optional canonical path of a directory or its parent (fd, parent, knownPath) -> byte string or null',
  socket: 'a socket descriptor (kernel, family, type): TCP, UDP or local, with the methods in SOCKET',
  getaddrinfo: 'name resolution (host, service, hints, callback)',
  getnameinfo: 'reverse resolution (address, flags, callback)',
  spawn: 'start a child process (kernel, spec, started, exited); a host without processes answers ENOSYS',
  kill: 'send a signal to another process (pid, signum, foreign): one the module did not start only when foreign',
  signal: 'deliver a signal to the module (signum, on, callback)',
  ttyMode: 'set a terminal descriptor to normal or raw mode',
  ttySize: 'a terminal descriptor\'s columns and rows',
  watch: 'watch a host path for changes (path, recursive, callback) -> {close}',
  sysinfo: 'pid, ppid, hostname, memory, load averages, uptime, cpus, uname',
};

// sys.fs.NAME: these Node fs functions, synchronous, throwing errors with
// a Node `code` ('ENOENT', ...); stat results with {bigint: true}.
export const FS = [
  'accessSync', 'chmodSync', 'chownSync', 'closeSync', 'constants', 'fchmodSync',
  'fchownSync', 'fdatasyncSync', 'fstatSync', 'fsyncSync', 'ftruncateSync',
  'futimesSync', 'lchmodSync', 'lchownSync', 'linkSync', 'lstatSync', 'lutimesSync',
  'mkdirSync', 'openSync', 'readdirSync', 'readlinkSync', 'readSync', 'renameSync',
  'rmdirSync', 'statfsSync', 'statSync', 'symlinkSync', 'unlinkSync', 'utimesSync',
  'writeSync',
];

// Methods of descriptors (kernel.mjs Desc) that the portable modules call;
// a host's socket, terminal and standard stream objects provide those that
// apply (Desc gives the rest a failing default).
export const SOCKET = [
  'accept', 'bind', 'connect', 'getopt', 'listen', 'mcast', 'nread', 'peername', 'poll',
  'pread', 'pwrite', 'read', 'recvfrom', 'seek', 'sendto', 'setopt', 'shutdown',
  'shutdownWrite', 'sockname', 'stat', 'write',
];

// Globals that exist in Node and not in a browser (an ES module has no
// `module` or `exports` even in Node), and ways to reach any global.
const NODE_GLOBALS = ['process', 'Buffer', 'require', '__dirname', '__filename', 'global',
  'setImmediate', 'clearImmediate', 'globalThis', 'self', 'window', 'eval', 'Function'];

// Web platform globals the modules may use besides ECMAScript's and
// WebAssembly's.
export const ALLOWED = ['TextEncoder', 'TextDecoder', 'crypto', 'setTimeout', 'clearTimeout'];

// Source with comments removed and string contents blanked (template
// literals keep their ${...} expressions).
export function code(src) {
  let out = '';
  let i = 0;
  const stack = [];
  const n = src.length;
  while (i < n) {
    const c = src[i], d = src[i + 1];
    if (stack.length > 0 && stack[stack.length - 1] === '`') {
      if (c === '\\') { i += 2; continue; }
      if (c === '`') { stack.pop(); out += '`'; i++; continue; }
      if (c === '$' && d === '{') { stack.push('{'); out += '${'; i += 2; continue; }
      i++;
      continue;
    }
    if (c === '/' && d === '/') { while (i < n && src[i] !== '\n') i++; continue; }
    if (c === '/' && d === '*') { i = src.indexOf('*/', i + 2); i = i < 0 ? n : i + 2; out += ' '; continue; }
    if (c === '\'' || c === '"') {
      out += c;
      i++;
      while (i < n && src[i] !== c) i += src[i] === '\\' ? 2 : 1;
      out += c;
      i++;
      continue;
    }
    if (c === '`') { stack.push('`'); out += '`'; i++; continue; }
    if (c === '{' && stack.length > 0) stack.push('{');
    if (c === '}' && stack.length > 0) {
      stack.pop();
      out += c;
      i++;
      continue;
    }
    out += c;
    i++;
  }
  return out;
}

// Problems in one module's source; `used` collects services it uses.
export function scan(name, src, used) {
  const problems = [];
  const raw = src;
  const text = code(src);
  for (const m of raw.matchAll(/^\s*(?:import|export)\b[^;]*?\bfrom\s+['"]([^'"]+)['"]/gm)) {
    if (!PORTABLE.map((p) => `./${p}`).includes(m[1])) problems.push(`${name} imports ${m[1]}`);
  }
  for (const m of raw.matchAll(/^\s*import\s+['"]([^'"]+)['"]/gm)) problems.push(`${name} imports ${m[1]}`);
  if (/\bimport\s*\(/.test(text)) problems.push(`${name} imports dynamically`);
  if (/\bimport\s*\.\s*meta\b/.test(text)) problems.push(`${name} uses import.meta`);
  const imports = text.match(/\bimport\b/g)?.length ?? 0;
  const plain = raw.match(/^import \{[^}]*\} from '\.\/(?:kernel|wasi|http|uv)\.mjs';$/gm)?.length ?? 0;
  if (imports !== plain) problems.push(`${name} has an import not of the form import { ... } from './NAME.mjs';`);
  if (/\\u/.test(text.replace(/(['"`])\1/g, ''))) problems.push(`${name} has an escaped identifier`);
  for (const g of NODE_GLOBALS) {
    const re = new RegExp(`(^|[^.\\w$])${g}\\b(?!\\s*:)`, 'm');
    if (re.test(text)) problems.push(`${name} uses the Node global ${g}`);
  }
  for (const m of text.matchAll(/\bsys\.(\w+)/g)) used.sys.add(m[1]);
  for (const m of text.matchAll(/\.fs\.(\w+)/g)) used.fs.add(m[1]);
  for (const m of text.matchAll(/\bd\.(\w+)\(/g)) used.desc.add(m[1]);
  return problems;
}

// Loads the portable modules in a realm with only the allowed globals and
// calls some of their imports through a `sys` that refuses unlisted
// services. Returns problems; adds the services called to `called`.
export async function isolated(hostDir, called) {
  const problems = [];
  if (typeof vm.SourceTextModule !== 'function') return ['node:vm modules need --experimental-vm-modules'];
  const globals = Object.fromEntries(ALLOWED.map((g) => [g, globalThis[g]]));
  const context = vm.createContext(globals);
  const mods = new Map();
  for (const f of PORTABLE) {
    mods.set(`./${f}`, new vm.SourceTextModule(readFileSync(`${hostDir}/${f}`, 'utf8'), { context, identifier: f }));
  }
  for (const m of mods.values()) {
    await m.link((spec) => {
      if (!mods.has(spec)) throw new Error(`refused import of ${spec}`);
      return mods.get(spec);
    });
  }
  for (const m of mods.values()) await m.evaluate();
  const { Kernel, Memory, PipeEnd, FT } = mods.get('./kernel.mjs').namespace;
  const { wasi, FileDesc, fileId } = mods.get('./wasi.mjs').namespace;
  const { uvHost } = mods.get('./uv.mjs').namespace;

  const refuse = (what, list) => (target) => new Proxy(target, {
    get(t, key) {
      if (typeof key !== 'string' || key === 'then') return t[key];
      if (!list.includes(key)) throw new Error(`${what}${key} is not a listed service`);
      if (what === 'sys.') called.add(key);
      return t[key];
    },
  });
  const sfs = refuse('sys.fs.', FS)(fs);
  const sys = refuse('sys.', Object.keys(SERVICES))({
    fs: sfs,
    monotonicNs: () => process.hrtime.bigint(),
    cpuNs: () => 0n,
    setImmediate: (f) => setImmediate(f),
    clearImmediate: (h) => clearImmediate(h),
    sleepSync: (ms) => Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, ms),
    identity: () => ({ uid: 0, gid: 0 }),
    signal: () => 0,
    sysinfo: () => ({ pid: 1, ppid: 0, ncpu: 1, pageSize: 65536, total: 1, free: 1, constrained: 1,
      rss: 1, uptimeMs: 1, loadavg: [0, 0, 0], hostname: 'isolated' }),
  });
  const dir = fs.mkdtempSync(`${os.tmpdir()}/portable-`);
  try {
    const memory = new WebAssembly.Memory({ initial: 1 });
    const mem = new Memory(false, () => memory);
    const k = new Kernel();
    const [outR, outW] = PipeEnd.pair(k, false);
    const [inR] = PipeEnd.pair(k, false);
    k.set(0, inR); k.set(1, outW); k.set(2, outW);
    const nfd = fs.openSync(dir, fs.constants.O_RDONLY | fs.constants.O_DIRECTORY);
    k.preopen('/', new FileDesc(sys, nfd, dir, FT.DIR, dir, fileId(fs.fstatSync(nfd, { bigint: true }))));
    const names = ['environ_sizes_get', 'fd_write', 'fd_read', 'path_open', 'fd_close', 'fd_readdir',
      'path_filestat_get', 'poll_oneoff', 'random_get'];
    const enc = (s) => [...new TextEncoder().encode(s)];
    const leb = (n) => { const o = []; do { let b = n & 0x7f; n >>>= 7; if (n) b |= 0x80; o.push(b); } while (n); return o; };
    const str = (s) => [...leb(enc(s).length), ...enc(s)];
    const imps = names.flatMap((n) => [...str('wasi_snapshot_preview1'), ...str(n), 0, 0]);
    const body = [...leb(names.length), ...imps];
    const module = new WebAssembly.Module(new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
      1, 4, 1, 0x60, 0, 0, 2, ...leb(body.length), ...body]));
    const w = wasi({ mem, kernel: k, sys, args: ['isolated'], env: { A: '1' } })(module);
    const uv = uvHost({ mem, kernel: k, sys, is64: false });
    const put = (p, s) => { mem.u8.set(enc(s), p); return enc(s).length; };
    const expect = (what, got, want) => { if (got !== want) problems.push(`${what}: ${got}, expected ${want}`); };

    expect('environ_sizes_get', w.environ_sizes_get(0, 4), 0);
    expect('environ count', mem.u32(0), 1);
    let len = put(1024, 'hello');
    mem.setU32(16, 1024); mem.setU32(20, len);
    expect('fd_write', w.fd_write(1, 16, 1, 24), 0);
    const got = new Uint8Array(16);
    expect('output', new TextDecoder().decode(got.subarray(0, outR.read(got))), 'hello');
    len = put(1100, 'f');
    expect('path_open', w.path_open(3, 1, 1100, len, 1, 1n << 6n, 0n, 0, 32), 0);
    const fd = mem.u32(32);
    expect('fd_write to a file', w.fd_write(fd, 16, 1, 24), 0);
    expect('fd_close', w.fd_close(fd), 0);
    expect('path_filestat_get', w.path_filestat_get(3, 1, 1100, len, 2048), 0);
    expect('size', mem.u64(2048 + 32), 5n);
    expect('fd_readdir', w.fd_readdir(3, 4096, 4096, 0n, 40), 0);
    expect('directory listing has f', new TextDecoder().decode(mem.bytes(4096, mem.u32(40))).includes('f'), true);
    expect('random_get', w.random_get(2048, 64), 0);
    // A clock-only poll from a plain call sleeps (sys.sleepSync).
    mem.setU64(512, 0n); mem.setU8(520, 0); mem.setU32(528, 1); mem.setU64(536, 5000000n); mem.setU16(552, 0);
    const t0 = performance.now();
    expect('poll_oneoff (clock)', w.poll_oneoff(512, 600, 1, 44), 0);
    expect('slept', performance.now() - t0 >= 4, true);
    let logical = 0n;
    const logicalSys = { monotonicNs: () => logical, advanceClock: (to) => { logical = to; } };
    const logicalWasi = wasi({ mem, kernel: k, sys: logicalSys, args: [], env: {} })(module);
    expect('poll_oneoff (logical clock)', logicalWasi.poll_oneoff(512, 600, 1, 44), 0);
    expect('logical clock reached the deadline', logical, 5000000n);
    // A read that must wait, from a plain call: JSPI refuses to suspend.
    mem.setU32(16, 1024); mem.setU32(20, 8);
    let r;
    try { r = w.fd_read(0, 16, 1, 24); } catch (e) { r = e.name; }
    expect('fd_read of an empty pipe (plain)', r, 'SuspendError');
    expect('io(SYSINFO)', uv.imports.io(25, 0, 0, 3072, 144, 0n), 0);
    expect('hostname', mem.cstr(3072 + 80), 'isolated');
    expect('io(PIPE)', uv.imports.io(11, 0, 0, 3300, 8, 0n), 0);
    expect('io(EVENTS)', uv.imports.io(30, 0, 0, 3400, 240, 0n), 0);
    uv.dispose();
    k.closeAll();
  } catch (e) {
    problems.push(`${e.name}: ${e.message}`);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
  return problems;
}

function selfTest() {
  const used = { sys: new Set(), fs: new Set(), desc: new Set() };
  const bad = [
    "import fs from 'node:fs';",
    "import { x } from './node.mjs';",
    'const a = process.env;',
    'Buffer.from(x);',
    'const y = `${process.pid}`;',
    'await import("os");',
    'globalThis.process.exit();',
    'const g = globalThis; g["pro" + "cess"];',
    'const \\u0070rocess = 1;',
    "import * as k from './kernel.mjs';",
    "import './node.mjs';",
    "import {\n x } from 'node:fs';",
    'new Function("return this")();',
  ];
  for (const b of bad) if (scan('sample', b, used).length === 0) return `not detected: ${b}`;
  const good = [
    "import { E } from './kernel.mjs';",
    "// process.exit()\nconst s = 'process.env';",
    'const o = { process: 1 }; x.process(); /* Buffer */',
    'const t = `Buffer ${a.b}`;',
  ];
  for (const g of good) {
    const p = scan('sample', g, used);
    if (p.length > 0) return `false alarm on ${JSON.stringify(g)}: ${p.join('; ')}`;
  }
  return null;
}

if (import.meta.url === `file://${process.argv[1]}`) {
  const hostDir = process.argv[2];
  const problems = [];
  const st = selfTest();
  if (st !== null) problems.push(`self-test: ${st}`);
  const used = { sys: new Set(), fs: new Set(), desc: new Set() };
  for (const f of PORTABLE) problems.push(...scan(f, readFileSync(`${hostDir}/${f}`, 'utf8'), used));
  const compare = (what, listed, seen) => {
    for (const s of seen) if (!listed.includes(s)) problems.push(`${what} ${s} is used but not listed`);
    for (const s of listed) if (!seen.has(s)) problems.push(`${what} ${s} is listed but not used`);
  };
  compare('sys.', Object.keys(SERVICES), used.sys);
  compare('sys.fs.', FS, used.fs);
  compare('descriptor method', SOCKET, used.desc);
  const scanned = problems.length === 0;
  const called = new Set();
  const loaded = await isolated(hostDir, called);
  for (const p of loaded) problems.push(`isolated load: ${p}`);
  for (const p of problems) process.stderr.write(`portable-check: ${p}\n`);
  if (scanned) {
    console.log(`ok ${PORTABLE.join(', ')}: no Node import or global in the source; ` +
      `${used.sys.size} services, ${used.fs.size} fs functions, ${used.desc.size} descriptor methods, as listed`);
  }
  if (loaded.length === 0) {
    console.log(`ok loaded without Node globals or modules (allowed: ${ALLOWED.join(', ')}); ` +
      `preview1 and libuv imports ran on ${called.size} listed services`);
  }
  process.exitCode = problems.length === 0 ? 0 : 1;
}
