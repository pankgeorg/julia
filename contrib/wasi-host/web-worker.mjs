// This file is a part of Julia. License is MIT: https://julialang.org/license

// A dedicated worker that runs one module (web-run.mjs boot). Messages in:
//   {type: 'start', config}     see boot(); once
//   {type: 'input', bytes}      bytes for standard input
//   {type: 'eof'}               end of standard input
//   {type: 'interrupt'}         an interrupt request
//   {type: 'resize', cols, rows}
// Messages out:
//   {type: 'out', fd, bytes}    output of descriptor 1 or 2
//   {type: 'started', times, bundleBytes, engineStack}
//   {type: 'exit', code, times}
//   {type: 'error', message}    the module could not be started
// The worker's JavaScript runs only while the module waits; the embedder
// ends a module that computes without waiting by terminating the worker.

import { boot, errorText } from './web-run.mjs';

let session = null;
const pending = [];

function handle(m) {
  const { sys } = session;
  if (m.type === 'input') sys.input(m.bytes);
  else if (m.type === 'eof') sys.endInput();
  else if (m.type === 'interrupt') sys.interrupt();
  else if (m.type === 'resize') sys.resize(m.cols, m.rows);
}

self.onmessage = async (e) => {
  const m = e.data;
  if (m.type !== 'start') {
    if (session === null) pending.push(m); else handle(m);
    return;
  }
  try {
    const out = (fd, u8) => postMessage({ type: 'out', fd, bytes: u8.slice() });
    session = await boot(m.config, out);
    postMessage({ type: 'started', times: session.times, bundleBytes: session.bundleBytes, engineStack: session.engineStack });
    for (const p of pending.splice(0)) handle(p);
    const code = await session.run.done;
    postMessage({ type: 'exit', code, times: session.times });
  } catch (err) {
    postMessage({ type: 'error', message: errorText(err) });
  }
};
