// This file is a part of Julia. License is MIT: https://julialang.org/license

// Serves a test page on 127.0.0.1, opens it in a headless browser, and
// exits with the status the page reports (or 124 when it does not report
// in time). The browser is started with a throwaway profile and resolves no
// name other than localhost.
//
// The browser leads a process group of its own, which this server owns with
// every descendant it has seen (a process that leaves the group is still
// known by its parent). However the server ends (the page reports, the
// browser exits first, the timeout, SIGINT, SIGTERM or SIGHUP, an uncaught
// error) it ends that whole tree, and it reports how many processes of it
// are left. Only SIGKILL to the server bypasses this: --pidfile records the
// group for whoever sent it.
//
// Status: the page's, 124 (timeout), 125 (the browser exited before the
// page reported), 126 (the page passed but processes of the browser's tree
// outlived it), 128 + N (signal N).
//
//   node serve.mjs [options] PAGE
//
//   --browser=PATH       browser executable (Chromium; Firefox if its name
//                        contains "firefox")
//   --profile=DIR        profile directory (created; must not exist unless
//                        --keep-profile)
//   --keep-profile       reuse DIR (a second run measures cached state)
//   --map=PREFIX=DIR     serve DIR under /PREFIX/ (repeatable)
//   --isolate            send the headers that make the page cross-origin
//                        isolated (SharedArrayBuffer, Atomics.wait)
//   --timeout=S          seconds before the check fails (default 600)
//   --out=FILE           where the page's `out` records go (default stdout)
//   --query=Q            query string added to PAGE
//   --browser-flag=F     an extra browser flag (repeatable)
//   --pref=NAME=JSON     an extra Firefox preference (repeatable)
//   --file=PATH=FILE     serve FILE at the URL path PATH (repeatable)
//   --handler=FILE      load a fixture request handler (return true if handled)
//   --pidfile=FILE       write the browser's process group id to FILE
//   --fresh-tab          discard session restore data on a test profile
//   --port=N             listen on port N (default: any free port). Storage
//                        belongs to an origin, which includes the port: page
//                        loads that share stored state on a kept profile
//                        need the same port.
//
// The page talks to the server with POST requests: /log (a line for the
// log), /out (bytes the module wrote to its standard output), /err (to its
// standard error), /done (JSON {code}). Every request is answered with
// "Cache-Control: no-cache" except files under a prefix whose name ends in
// "-cached", which are cacheable for an hour (code caching). POST /kill ends
// processes with SIGKILL at once, as a crash would: with the body
// "renderer", the renderer processes only (a tab that crashed or was closed
// without warning; the browser process, which owns the page's storage,
// lives on and is then ended as at /done after two seconds); otherwise the
// browser's whole tree. The server's status is then 0.

import http from 'node:http';
import fs from 'node:fs';
import path from 'node:path';
import { spawn } from 'node:child_process';
import { pathToFileURL } from 'node:url';
import process from 'node:process';

const args = process.argv.slice(2);
const opt = { flags: [], maps: [], files: new Map(), isolate: false, timeout: 600, keep: false, out: null, query: '',
  prefs: {}, pidfile: null, port: 0 };
let page = null;
for (const a of args) {
  if (a.startsWith('--browser=')) opt.browser = a.slice(10);
  else if (a.startsWith('--profile=')) opt.profile = a.slice(10);
  else if (a === '--keep-profile') opt.keep = true;
  else if (a.startsWith('--map=')) {
    const [prefix, dir] = a.slice(6).split(/=(.*)/s);
    opt.maps.push({ prefix: `/${prefix}/`, dir: path.resolve(dir) });
  } else if (a === '--isolate') opt.isolate = true;
  else if (a.startsWith('--timeout=')) opt.timeout = Number(a.slice(10));
  else if (a.startsWith('--out=')) opt.out = a.slice(6);
  else if (a.startsWith('--query=')) opt.query = a.slice(8);
  else if (a.startsWith('--browser-flag=')) opt.flags.push(a.slice(15));
  else if (a.startsWith('--file=')) { const [u, f] = a.slice(7).split(/=(.*)/s); opt.files.set(u, path.resolve(f)); }
  else if (a.startsWith('--handler=')) opt.handler = a.slice(10);
  else if (a.startsWith('--pidfile=')) opt.pidfile = a.slice(10);
  else if (a === '--fresh-tab') opt.freshTab = true;
  else if (a.startsWith('--port=')) opt.port = Number(a.slice(7));
  else if (a.startsWith('--pref=')) { const [k, v] = a.slice(7).split(/=(.*)/s); opt.prefs[k] = JSON.parse(v); }
  else page = a;
}
if (!opt.browser || !opt.profile || !page) {
  process.stderr.write('usage: serve.mjs --browser=PATH --profile=DIR [--map=PREFIX=DIR]... [--isolate] PAGE\n');
  process.exit(2);
}
if (!opt.keep && fs.existsSync(opt.profile)) {
  process.stderr.write(`serve: ${opt.profile} exists\n`);
  process.exit(2);
}
fs.mkdirSync(opt.profile, { recursive: true });
if (opt.freshTab) {
  for (const d of ['Default/Sessions', 'Default/Current Session', 'Default/Current Tabs', 'sessionstore-backups'])
    fs.rmSync(path.join(opt.profile, d), { recursive: true, force: true });
}

const TYPES = {
  '.html': 'text/html; charset=utf-8', '.mjs': 'text/javascript', '.js': 'text/javascript',
  '.wasm': 'application/wasm', '.json': 'application/json', '.tar': 'application/x-tar',
  '.txt': 'text/plain; charset=utf-8', '.jl': 'text/plain; charset=utf-8',
};
const t0 = performance.now();
const stamp = () => ((performance.now() - t0) / 1000).toFixed(3).padStart(8);
const outFile = opt.out ? fs.openSync(opt.out, 'w') : 1;
let browser = null;
let finished = false;

function headers(extra = {}) {
  const h = { ...extra };
  if (opt.isolate) {
    h['Cross-Origin-Opener-Policy'] = 'same-origin';
    h['Cross-Origin-Embedder-Policy'] = 'require-corp';
    h['Cross-Origin-Resource-Policy'] = 'same-origin';
  }
  return h;
}

function body(req) {
  return new Promise((resolve) => {
    const chunks = [];
    req.on('data', (c) => chunks.push(c));
    req.on('end', () => resolve(Buffer.concat(chunks)));
  });
}

const handleFixture = opt.handler && (await import(pathToFileURL(path.resolve(opt.handler)))).default;

const server = http.createServer(async (req, res) => {
  const url = new URL(req.url, 'http://127.0.0.1');
  if (handleFixture && await handleFixture(req, res, url)) return;
  if (req.method === 'POST') {
    const b = await body(req);
    res.writeHead(204, headers());
    res.end();
    if (url.pathname === '/log') process.stderr.write(`[${stamp()}] ${b.toString()}\n`);
    else if (url.pathname === '/out') fs.writeSync(outFile, b);
    else if (url.pathname === '/err') process.stderr.write(b);
    else if (url.pathname === '/done') finish(JSON.parse(b.toString()).code);
    else if (url.pathname === '/kill') crash(b.toString());
    return;
  }
  let file = opt.files.get(url.pathname);
  const m = opt.maps.find((x) => url.pathname.startsWith(x.prefix));
  if (file === undefined) {
    if (!m) { res.writeHead(404, headers()); res.end(); return; }
    const rel = decodeURIComponent(url.pathname.slice(m.prefix.length));
    file = path.resolve(m.dir, rel);
    if (file !== m.dir && !file.startsWith(`${m.dir}/`)) { res.writeHead(403, headers()); res.end(); return; }
  }
  let st;
  try { st = fs.statSync(file); } catch { res.writeHead(404, headers()); res.end(); return; }
  if (!st.isFile()) { res.writeHead(404, headers()); res.end(); return; }
  const cached = m?.prefix.endsWith('-cached/') ?? false;
  const etag = `"${st.size}-${st.mtimeMs}"`;
  const h = headers({
    'Content-Type': TYPES[path.extname(file)] ?? 'application/octet-stream',
    'Content-Length': st.size,
    'Cache-Control': cached ? 'max-age=3600' : 'no-cache',
    ETag: etag,
    'Last-Modified': st.mtime.toUTCString(),
  });
  if (req.headers['if-none-match'] === etag) { res.writeHead(304, h); res.end(); return; }
  res.writeHead(200, h);
  fs.createReadStream(file).pipe(res);
});

// Process information comes from /proc where there is one; elsewhere only
// the process group is known, and memory is not sampled.
const haveProc = fs.existsSync('/proc/self/stat');
const statFields = (pid) => {
  const s = fs.readFileSync(`/proc/${pid}/stat`, 'utf8');
  return s.slice(s.lastIndexOf(')') + 2).split(' ');
};

// The descendants of `root`, and `root`.
function processes(root) {
  if (!haveProc) return [root];
  const kids = new Map();
  for (const p of fs.readdirSync('/proc')) {
    if (!/^\d+$/.test(p)) continue;
    try {
      const ppid = Number(statFields(p)[1]);
      if (!kids.has(ppid)) kids.set(ppid, []);
      kids.get(ppid).push(Number(p));
    } catch {}
  }
  const out = [];
  const walk = (pid) => {
    for (const c of kids.get(pid) ?? []) {
      out.push(c);
      walk(c);
    }
  };
  out.push(root);
  walk(root);
  return out;
}
// The browser's process tree: its group, and every descendant seen (by
// pid and start time, so that a reused pid is not taken for it).
const seen = new Map();
const startTime = (pid) => { try { return statFields(pid)[19]; } catch { return null; } };
function track(tree = browser ? processes(browser.pid) : []) {
  for (const p of tree) if (!seen.has(p)) { const t = startTime(p); if (t) seen.set(p, t); }
}
function signalTree(sig) {
  if (!browser) return;
  if (haveProc) track();
  try { process.kill(-browser.pid, sig); } catch {}
  for (const [p, t] of seen) if (startTime(p) === t) { try { process.kill(p, sig); } catch {} }
}
// Live (not zombie) processes of the tree.
function treeLeft() {
  if (!browser) return 0;
  if (!haveProc) { try { process.kill(-browser.pid, 0); return 1; } catch { return 0; } }
  let n = 0;
  for (const p of fs.readdirSync('/proc')) {
    if (!/^\d+$/.test(p)) continue;
    try {
      const f = statFields(p);
      if (f[0] !== 'Z' && (Number(f[2]) === browser.pid || seen.get(Number(p)) === f[19])) n++;
    } catch {}
  }
  return n;
}
function leftReport() {
  const left = treeLeft();
  process.stderr.write(`[${stamp()}] browser process tree: ${left} left\n`);
  return left;
}

// Peak resident memory of the browser's processes (VmHWM), by type. A scan
// of /proc can take a tenth of a second on a busy machine, during which this
// server answers nothing: once per sample.
const peak = { renderer: 0, gpu: 0, total: 0, other: 0 };
function sample() {
  if (!browser || !haveProc) return;
  const tree = processes(browser.pid);
  track(tree);
  let total = 0;
  for (const pid of tree) {
    try {
      const status = fs.readFileSync(`/proc/${pid}/status`, 'utf8');
      const rss = Number(/VmRSS:\s+(\d+)/.exec(status)?.[1] ?? 0) * 1024;
      const hwm = Number(/VmHWM:\s+(\d+)/.exec(status)?.[1] ?? 0) * 1024;
      const cmd = fs.readFileSync(`/proc/${pid}/cmdline`, 'utf8');
      const type = /--type=renderer|-contentproc/.test(cmd) ? 'renderer' : /--type=gpu/.test(cmd) ? 'gpu' : 'other';
      peak[type] = Math.max(peak[type], hwm);
      total += rss;
    } catch {}
  }
  peak.total = Math.max(peak.total, total);
}
const sampler = setInterval(sample, 500);

function finish(code) {
  if (finished) return;
  finished = true;
  sample();
  clearInterval(sampler);
  const mb = (x) => `${(x / 2 ** 20).toFixed(0)} MB`;
  process.stderr.write(`[${stamp()}] done: status ${code}; peak resident: renderer ${mb(peak.renderer)}, `
    + `sum of browser processes ${mb(peak.total)}\n`);
  server.close();
  server.closeAllConnections?.();
  process.exitCode = code;
  signalTree('SIGTERM');
  const deadline = Date.now() + 3000;
  const poll = setInterval(() => {
    if (Date.now() < deadline && (browser.exitCode === null && browser.signalCode === null || treeLeft() > 0)) return;
    clearInterval(poll);
    signalTree('SIGKILL');
    setTimeout(() => {
      if (leftReport() > 0 && code === 0) process.exitCode = 126;
      process.exit();
    }, 300);
  }, 100);
}

function crash(what) {
  if (finished) return;
  if (what === 'renderer') {
    if (!haveProc) return finish(1);
    let n = 0;
    for (const pid of processes(browser.pid)) {
      try {
        if (/--type=renderer|-contentproc/.test(fs.readFileSync(`/proc/${pid}/cmdline`, 'utf8'))) { process.kill(pid, 'SIGKILL'); n++; }
      } catch {}
    }
    process.stderr.write(`[${stamp()}] killed ${n} renderer processes on request\n`);
    if (n === 0) return finish(1);
    finished = true;
    setTimeout(() => { finished = false; finish(0); }, 2000);
    return;
  }
  finished = true;
  sample();
  clearInterval(sampler);
  process.stderr.write(`[${stamp()}] killed the browser on request\n`);
  signalTree('SIGKILL');
  setTimeout(() => {
    signalTree('SIGKILL');
    if (leftReport() > 0) process.exitCode = 126;
    process.exit();
  }, 500);
}

for (const [sig, n] of [['SIGINT', 2], ['SIGTERM', 15], ['SIGHUP', 1]]) {
  process.on(sig, () => {
    process.stderr.write(`[${stamp()}] ${sig}: ending the browser\n`);
    finished = true;
    signalTree('SIGKILL');
    setTimeout(() => { leftReport(); process.exit(128 + n); }, 300);
  });
}
process.on('uncaughtException', (e) => {
  process.stderr.write(`serve: ${e?.stack ?? e}\n`);
  signalTree('SIGKILL');
  process.exit(1);
});
process.on('exit', () => signalTree('SIGKILL'));

server.listen(opt.port, '127.0.0.1', () => {
  const { port } = server.address();
  const url = `http://localhost:${port}${page}${opt.query ? `?${opt.query}` : ''}`;
  process.stderr.write(`[${stamp()}] serving ${url}\n`);
  const firefox = /firefox/.test(path.basename(opt.browser));
  const flags = firefox
    ? ['--headless', '--no-remote', '--profile', opt.profile, ...opt.flags, url]
    : [
      '--headless=new', '--no-sandbox', `--user-data-dir=${opt.profile}`, '--no-first-run',
      '--no-default-browser-check', '--disable-gpu', '--disable-background-networking',
      '--disable-component-update', '--disable-sync', '--disable-extensions', '--no-pings',
      '--disable-domain-reliability', '--disable-client-side-phishing-detection',
      '--disable-features=MediaRouter,OptimizationHints,Translate,AutofillServerCommunication',
      '--host-resolver-rules=MAP * ~NOTFOUND, EXCLUDE localhost',
      '--enable-logging=stderr', '--v=0', ...opt.flags, url,
    ];
  if (firefox) {
    // No traffic other than to this server: every other host goes to a
    // closed local port; no update, telemetry or safe-browsing requests.
    const prefs = {
      'network.proxy.type': 1, 'network.proxy.http': '127.0.0.1', 'network.proxy.http_port': 9,
      'network.proxy.ssl': '127.0.0.1', 'network.proxy.ssl_port': 9, 'network.proxy.no_proxies_on': 'localhost',
      'network.proxy.allow_hijacking_localhost': false, 'network.dns.disablePrefetch': true,
      'network.captive-portal-service.enabled': false, 'network.connectivity-service.enabled': false,
      'app.update.enabled': false, 'app.update.auto': false, 'browser.safebrowsing.malware.enabled': false,
      'browser.safebrowsing.phishing.enabled': false, 'browser.safebrowsing.downloads.enabled': false,
      'datareporting.healthreport.uploadEnabled': false, 'datareporting.policy.dataSubmissionEnabled': false,
      'toolkit.telemetry.enabled': false, 'app.normandy.enabled': false, 'extensions.update.enabled': false,
      'browser.shell.checkDefaultBrowser': false, 'browser.startup.homepage_override.mstone': 'ignore',
      'browser.newtabpage.enabled': false, 'browser.ping-centre.telemetry': false,
      'devtools.console.stdout.content': true, 'browser.aboutwelcome.enabled': false,
      ...opt.prefs,
    };
    fs.writeFileSync(path.join(opt.profile, 'user.js'),
      Object.entries(prefs).map(([k, v]) => `user_pref(${JSON.stringify(k)}, ${JSON.stringify(v)});\n`).join(''));
  }
  const logName = path.join(opt.profile, '..', `${path.basename(opt.profile)}.browser.log`);
  const log = fs.openSync(logName, 'w');
  browser = spawn(opt.browser, flags, { stdio: ['ignore', log, log], detached: true });
  if (opt.pidfile && browser.pid !== undefined) fs.writeFileSync(opt.pidfile, `${browser.pid}\n`);
  browser.on('exit', (code, signal) => {
    if (!finished) {
      process.stderr.write(`[${stamp()}] browser exited (${code ?? signal}) before the page reported; the end of its log:\n`);
      try {
        const lines = fs.readFileSync(logName, 'utf8').trimEnd().split('\n').slice(-12);
        process.stderr.write(lines.map((l) => `  | ${l}\n`).join(''));
      } catch {}
      finish(125);
    }
  });
});

setTimeout(() => {
  process.stderr.write(`[${stamp()}] timeout after ${opt.timeout} s\n`);
  finish(124);
}, opt.timeout * 1000).unref();
