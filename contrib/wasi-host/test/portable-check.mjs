// This file is a part of Julia. License is MIT: https://julialang.org/license

// Checks that kernel.mjs, wasi.mjs and uv.mjs run on any JavaScript host
// with WebAssembly and JSPI: they import only each other, use no Node
// global, and reach the host only through the services listed below (the
// `sys` object), which a host other than node.mjs, such as a browser's,
// must implement.
//
//   node portable-check.mjs HOSTDIR
//
// Fails if a module uses a service the list lacks, or the list names one
// no module uses.

import { readFileSync } from 'node:fs';
import process from 'node:process';

const PORTABLE = ['kernel.mjs', 'wasi.mjs', 'uv.mjs'];

// The services, `sys.NAME`. Asynchronous ones report through callbacks;
// errors are -errno with the values of kernel.mjs (E).
export const SERVICES = {
  monotonicNs: 'monotonic clock, BigInt nanoseconds',
  cpuNs: 'process CPU time, BigInt nanoseconds',
  setImmediate: 'run a callback after pending host events',
  sleepSync: 'block the thread for ms milliseconds (Atomics.wait); optional: without it, a clock-only poll_oneoff from a plain call fails',
  identity: '{uid, gid} of the files the module creates',
  interfaces: 'network interfaces: [{name, index, internal, mac, family, address, netmask, scopeid}]',
  fs: 'synchronous file system with the Node fs signatures listed in FS',
  socket: 'a socket descriptor (kernel, family, type): TCP, UDP or local, with the methods in SOCKET',
  getaddrinfo: 'name resolution (host, service, hints, callback)',
  getnameinfo: 'reverse resolution (address, flags, callback)',
  spawn: 'start a child process (kernel, spec, started, exited); a host without processes answers ENOSYS',
  kill: 'send a signal to a process',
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
// `module` or `exports` even in Node).
const NODE_GLOBALS = ['process', 'Buffer', 'require', '__dirname', '__filename', 'global',
  'setImmediate', 'clearImmediate'];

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
  for (const g of NODE_GLOBALS) {
    const re = new RegExp(`(^|[^.\\w$])${g}\\b(?!\\s*:)`, 'm');
    if (re.test(text)) problems.push(`${name} uses the Node global ${g}`);
  }
  for (const m of text.matchAll(/\bsys\.(\w+)/g)) used.sys.add(m[1]);
  for (const m of text.matchAll(/\.fs\.(\w+)/g)) used.fs.add(m[1]);
  for (const m of text.matchAll(/\bd\.(\w+)\(/g)) used.desc.add(m[1]);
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
  for (const p of problems) process.stderr.write(`portable-check: ${p}\n`);
  if (problems.length === 0) {
    console.log(`ok ${PORTABLE.join(', ')}: no Node import or global; ` +
      `${used.sys.size} services, ${used.fs.size} fs functions, ${used.desc.size} descriptor methods, as listed`);
  }
  process.exitCode = problems.length === 0 ? 0 : 1;
}
