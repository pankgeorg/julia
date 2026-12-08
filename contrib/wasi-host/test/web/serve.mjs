// This file is a part of Julia. License is MIT: https://julialang.org/license

// Serves a test page on 127.0.0.1, opens it in a headless browser, and
// exits with the status the page reports (or 124 when it does not report
// in time). The browser is started with a throwaway profile, resolves no
// name other than localhost, and is killed when the check ends.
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
//
// The page talks to the server with POST requests: /log (a line for the
// log), /out (bytes the module wrote to its standard output), /err (to its
// standard error), /done (JSON {code}). Every request is answered with
// "Cache-Control: no-cache" except files under a prefix whose name ends in
// "-cached", which are cacheable for an hour (code caching).

import http from 'node:http';
import fs from 'node:fs';
import path from 'node:path';
import { spawn } from 'node:child_process';
import process from 'node:process';

const args = process.argv.slice(2);
const opt = { flags: [], maps: [], isolate: false, timeout: 600, keep: false, out: null, query: '', prefs: {} };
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

const server = http.createServer(async (req, res) => {
  const url = new URL(req.url, 'http://127.0.0.1');
  if (req.method === 'POST') {
    const b = await body(req);
    res.writeHead(204, headers());
    res.end();
    if (url.pathname === '/log') process.stderr.write(`[${stamp()}] ${b.toString()}\n`);
    else if (url.pathname === '/out') fs.writeSync(outFile, b);
    else if (url.pathname === '/err') process.stderr.write(b);
    else if (url.pathname === '/done') finish(JSON.parse(b.toString()).code);
    return;
  }
  const m = opt.maps.find((x) => url.pathname.startsWith(x.prefix));
  if (!m) { res.writeHead(404, headers()); res.end(); return; }
  const rel = decodeURIComponent(url.pathname.slice(m.prefix.length));
  const file = path.resolve(m.dir, rel);
  if (file !== m.dir && !file.startsWith(`${m.dir}/`)) { res.writeHead(403, headers()); res.end(); return; }
  let st;
  try { st = fs.statSync(file); } catch { res.writeHead(404, headers()); res.end(); return; }
  if (!st.isFile()) { res.writeHead(404, headers()); res.end(); return; }
  const cached = m.prefix.endsWith('-cached/');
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

// Peak resident memory of the browser's processes (VmHWM), by type.
function processes(root) {
  const kids = new Map();
  for (const p of fs.readdirSync('/proc')) {
    if (!/^\d+$/.test(p)) continue;
    try {
      const stat = fs.readFileSync(`/proc/${p}/stat`, 'utf8');
      const ppid = Number(stat.slice(stat.lastIndexOf(')') + 2).split(' ')[1]);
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
const peak = { renderer: 0, gpu: 0, total: 0, other: 0 };
function sample() {
  if (!browser) return;
  let total = 0;
  for (const pid of processes(browser.pid)) {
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
const sampler = setInterval(sample, 200);

function finish(code) {
  if (finished) return;
  finished = true;
  sample();
  clearInterval(sampler);
  const mb = (x) => `${(x / 2 ** 20).toFixed(0)} MB`;
  process.stderr.write(`[${stamp()}] done: status ${code}; peak resident: renderer ${mb(peak.renderer)}, `
    + `sum of browser processes ${mb(peak.total)}\n`);
  if (browser && browser.exitCode === null) {
    browser.kill('SIGTERM');
    setTimeout(() => { try { browser.kill('SIGKILL'); } catch {} }, 3000).unref();
  }
  server.close();
  server.closeAllConnections?.();
  process.exitCode = code;
}

server.listen(0, '127.0.0.1', () => {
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
  const log = fs.openSync(path.join(opt.profile, '..', `${path.basename(opt.profile)}.browser.log`), 'w');
  browser = spawn(opt.browser, flags, { stdio: ['ignore', log, log] });
  browser.on('exit', (code, signal) => {
    if (!finished) {
      process.stderr.write(`[${stamp()}] browser exited (${code ?? signal}) before the page reported\n`);
      finish(125);
    }
  });
});

setTimeout(() => {
  process.stderr.write(`[${stamp()}] timeout after ${opt.timeout} s\n`);
  finish(124);
}, opt.timeout * 1000).unref();
