// This file is a part of Julia. License is MIT: https://julialang.org/license

// Runs a case in this page (?where=page) or in a dedicated worker
// (?where=worker, the default) and reports to serve.mjs. A case
// (?case=URL) is JSON: {config (web-run.mjs boot), steps}, with steps as
// the pseudo-terminal driver's:
//   {"expect": REGEX, "timeout": S}  output (1 and 2 together) matches, after
//                                     the previous match
//   {"send": TEXT}                    standard input
//   {"eof": true}                     end of standard input
//   {"interrupt": true}               an interrupt request (as SIGINT)
//   {"resize": [COLS, ROWS]}           a terminal resize (SIGWINCH)
//   {"pageScript": URL, "args": [...]} run a fixture module's default export in the page
//   {"sleep": S}
//   {"exit": CODE, "timeout": S}      the module ends with CODE
//   {"kill": "renderer" or "browser"} the server ends those processes with
//                                     SIGKILL (serve.mjs /kill); nothing
//                                     after this step runs
// The page reports status 0 if every step passed. A worker whose module
// does not end in time is terminated. ?linger=S keeps the page open S
// seconds before reporting; ?engineStack=BYTES replaces the measured value
// passed to the module's engine_stack export.

const q = new URLSearchParams(location.search);
const where = q.get('where') ?? 'worker';
const post = (p, b) => fetch(p, { method: 'POST', body: b });
const log = (s) => post('/log', s);
const t0 = performance.now();
const secs = () => ((performance.now() - t0) / 1000).toFixed(2);

const caseUrl = q.get('case');
const kase = await (await fetch(caseUrl)).json();
if (kase.config.args) kase.config.args = kase.config.args.map((arg) => arg.replaceAll('{origin}', location.origin));
if (kase.config.env) for (const [key, value] of Object.entries(kase.config.env))
  kase.config.env[key] = value.replaceAll('{origin}', location.origin);
const steps = kase.steps ?? [{ exit: 0, timeout: 600 }];
if (q.has('engineStack')) kase.config.engineStack = Number(q.get('engineStack'));
// An error's message and where it was thrown (web-run.mjs errorText; this
// page may fail before that module loads).
const errorText = (e) => {
  const text = `${e}`;
  const stack = e?.stack;
  if (typeof stack !== 'string' || stack === '') return text;
  return stack.includes(text) ? stack : `${text}\n${stack}`;
};
const stackText = (h) => (h === null ? 'none (no engine_stack export)' : h.measured === null
  ? `${h.bytes} bytes (given)` : `${h.bytes} bytes (measured ${h.measured} in ${h.ms} ms)`);
const enc = new TextEncoder();
const dec = new TextDecoder();

let text = '';
let pos = 0;
let firstOutput = null;
let exitCode = null;
let changed = () => {};
const outQueue = { 1: [], 2: [] };
let flushTimer = null;
const flush = async () => {
  flushTimer = null;
  for (const fd of [1, 2]) {
    const chunks = outQueue[fd].splice(0);
    if (chunks.length === 0) continue;
    const n = chunks.reduce((s, c) => s + c.length, 0);
    const b = new Uint8Array(n);
    let o = 0;
    for (const c of chunks) { b.set(c, o); o += c.length; }
    await post(fd === 1 ? '/out' : '/err', b);
  }
};
const onOut = (fd, u8) => {
  if (fd === 1 && firstOutput === null) firstOutput = performance.now() - t0;
  const copy = u8.slice();
  outQueue[fd].push(copy);
  text += dec.decode(copy, { stream: true });
  if (flushTimer === null) flushTimer = setTimeout(flush, 50);
  changed();
};

let control;
const pendingControl = [];
const sendControl = (method, ...args) => {
  if (control) control[method](...args);
  else pendingControl.push([method, args]);
};
let terminate = null;
const exited = new Promise((resolve) => {
  if (where === 'page') {
    import('../../web-run.mjs').then(async ({ boot }) => {
      const s = await boot(kase.config, onOut);
      log(`started in the page: ${JSON.stringify(s.times)}; bundles ${s.bundleBytes} bytes; engine stack ${stackText(s.engineStack)}`);
      control = s.sys;
      for (const [method, args] of pendingControl.splice(0)) control[method](...args);
      resolve(await s.run.done);
    }).catch((e) => { log(`failed to start: ${errorText(e)}`); resolve(-1); });
  } else {
    const w = new Worker(new URL('../../web-worker.mjs', import.meta.url), { type: 'module' });
    terminate = () => w.terminate();
    control = {
      input: (bytes) => w.postMessage({ type: 'input', bytes }),
      endInput: () => w.postMessage({ type: 'eof' }),
      interrupt: () => w.postMessage({ type: 'interrupt' }),
      resize: (cols, rows) => w.postMessage({ type: 'resize', cols, rows }),
    };
    w.onmessage = (e) => {
      const m = e.data;
      if (m.type === 'out') onOut(m.fd, m.bytes);
      else if (m.type === 'started') log(`started in a worker: ${JSON.stringify(m.times)}; bundles ${m.bundleBytes} bytes; engine stack ${stackText(m.engineStack)}`);
      else if (m.type === 'exit') resolve(m.code);
      else if (m.type === 'error') { log(`failed to start: ${m.message}`); resolve(-1); }
    };
    w.onerror = (e) => { log(`worker error: ${e.message}`); resolve(-1); };
    w.postMessage({ type: 'start', config: kase.config });
  }
}).then((code) => { exitCode = code; changed(); return code; });

const sleep = (s) => new Promise((r) => setTimeout(r, s * 1000));
// Resolves at the next output or exit, or after `ms`.
const next = (ms) => new Promise((r) => { const t = setTimeout(r, ms); changed = () => { clearTimeout(t); changed = () => {}; r(); }; });

let ok = true;
for (let i = 0; i < steps.length && ok; i++) {
  const step = steps[i];
  const t = performance.now();
  if ('expect' in step) {
    const rx = new RegExp(step.expect, 'g');
    const deadline = t + (step.timeout ?? 60) * 1000;
    let m = null;
    for (;;) {
      rx.lastIndex = pos;
      m = rx.exec(text);
      if (m || performance.now() > deadline || exitCode !== null) break;
      await next(Math.max(0, deadline - performance.now()));
    }
    if (m) {
      pos = m.index + m[0].length;
      await log(`STEP ${i} expect ${JSON.stringify(step.expect)}: ok after ${((performance.now() - t) / 1000).toFixed(2)}s (t=${secs()}s)`);
    } else {
      ok = false;
      await log(`STEP ${i} expect ${JSON.stringify(step.expect)}: FAILED after ${((performance.now() - t) / 1000).toFixed(2)}s${exitCode !== null ? ` (exited ${exitCode})` : ''}`);
    }
  } else if ('send' in step) {
    sendControl('input', enc.encode(step.send));
    await log(`STEP ${i} send ${JSON.stringify(step.send)} (t=${secs()}s)`);
  } else if ('eof' in step) {
    sendControl('endInput');
  } else if ('interrupt' in step) {
    sendControl('interrupt');
    await log(`STEP ${i} interrupt (t=${secs()}s)`);
  } else if ('resize' in step) {
    sendControl('resize', ...step.resize);
    await log(`STEP ${i} resize ${step.resize.join('x')} (t=${secs()}s)`);
  } else if ('pageScript' in step) {
    try {
      if (where !== 'page') throw new Error('pageScript requires where=page');
      const { default: run } = await import(step.pageScript);
      await run(...(step.args ?? []));
    } catch (e) {
      ok = false;
      await log(`STEP ${i} page script: FAILED: ${errorText(e)}`);
    }
  } else if ('kill' in step) {
    await flush();
    await log(`STEP ${i} kill ${step.kill} (t=${secs()}s)`);
    await post('/kill', step.kill);
    await new Promise(() => {});
  } else if ('sleep' in step) {
    await sleep(step.sleep);
  } else if ('exit' in step) {
    const timeout = sleep(step.timeout ?? 60).then(() => 'timeout');
    const r = await Promise.race([exited, timeout]);
    const good = r === step.exit;
    ok = good;
    await log(`STEP ${i} exit expected ${step.exit}: ${good ? 'ok' : 'FAILED'} (status ${r}, t=${secs()}s)`);
    if (r === 'timeout' && terminate) { terminate(); await log('worker terminated'); }
  }
}
if (!ok && terminate) { terminate(); await log('worker terminated'); }
await flush();
// Keeps the page open (the browser may write its code cache meanwhile).
if (q.has('linger')) await sleep(Number(q.get('linger')));
await log(`first byte on standard output at ${firstOutput === null ? 'never' : `${(firstOutput / 1000).toFixed(2)} s`}; ${where}`);
await post('/done', JSON.stringify({ code: ok ? 0 : 1 }));
