// This file is a part of Julia. License is MIT: https://julialang.org/license

// A dedicated worker that runs one module (web-run.mjs boot). Messages in:
//   {type: 'start', config}     see boot(); once
//   {type: 'cancel-start'}     cancel an in-progress boot
//   {type: 'input', bytes}      bytes for standard input
//   {type: 'eof'}               end of standard input
//   {type: 'interrupt'}         an interrupt request
//   {type: 'resize', cols, rows}
//   {type: 'loopback', ...}     a connection to a loopback listener of the
//                               module (loopback.mjs WorkerLoopback)
//   {type: 'store', op, id}     the persistent mounts (config.persist):
//                               op 'flush' (write what is pending and wait
//                               for it), 'checkpoint' (request an automatic
//                               save), 'stats', 'clear' (remove every file
//                               of every mount) or 'export' (a tar archive
//                               of mount `index`, default 0)
// Messages out:
//   {type: 'out', fd, bytes}    output of descriptor 1 or 2
//   {type: 'started', times, bundleBytes, engineStack}
//   {type: 'exit', code, times}
//   {type: 'error', message}    start or final store commit failed
//   {type: 'loopback', ...}     the module's side of those connections
//   {type: 'store', id, result} or {type: 'store', id, error}
// The worker's JavaScript runs only while the module waits; the embedder
// ends a module that computes without waiting by terminating the worker.

import { boot, errorText } from './web-run.mjs';
import { relayLoopback } from './loopback.mjs';

export function workerHandler(bootSession = boot) {
  const startup = new AbortController();
  let session = null;
  const pending = [];
  const connections = new Map();

  function handle(m) {
    const { sys } = session;
    if (m.type === 'input') sys.input(m.bytes);
    else if (m.type === 'eof') sys.endInput();
    else if (m.type === 'interrupt') sys.interrupt();
    else if (m.type === 'resize') sys.resize(m.cols, m.rows);
    else if (m.type === 'store') store(m);
    else if (m.type === 'loopback') relayLoopback(sys.loopback, connections, m, (r) => postMessage(r, r.bytes ? [r.bytes.buffer] : []));
  }

  async function store(m) {
    const mounts = session.persist;
    try {
      let result;
      if (m.op === 'flush' || m.op === 'clear') {
        if (!mounts.length) throw new Error('no persistent mounts');
        for (const p of mounts) p.requireWriter();
      }
      if (m.op === 'flush') await Promise.all(mounts.map((p) => p.flush()));
      else if (m.op === 'checkpoint') mounts.forEach((p) => p.checkpoint(true));
      else if (m.op === 'stats') result = mounts.map((p) => p.stats());
      else if (m.op === 'clear') { await Promise.all(mounts.map((p) => p.clear())); result = mounts.map((p) => p.stats()); }
      else if (m.op === 'export') {
        result = mounts[m.index ?? 0].exportTar();
        postMessage({ type: 'store', id: m.id, result }, [result.buffer]);
        return;
      } else throw new Error(`unknown store operation ${m.op}`);
      postMessage({ type: 'store', id: m.id, result });
    } catch (err) {
      postMessage({ type: 'store', id: m.id, error: errorText(err) });
    }
  }

  return async (e) => {
    const m = e.data;
    if (m.type === 'cancel-start') {
      if (session === null) startup.abort();
      return;
    }
    if (m.type !== 'start') {
      if (session === null) pending.push(m); else handle(m);
      return;
    }
    try {
      const out = (fd, u8) => postMessage({ type: 'out', fd, bytes: u8.slice() });
      session = await bootSession(m.config, out, { signal: startup.signal });
      postMessage({ type: 'started', times: session.times, bundleBytes: session.bundleBytes, engineStack: session.engineStack });
      for (const p of pending.splice(0)) handle(p);
      const code = await session.run.done;
      postMessage({ type: 'exit', code, times: session.times });
    } catch (err) {
      postMessage({ type: 'error', message: errorText(err) });
    }
  };
}

self.onmessage = workerHandler();
