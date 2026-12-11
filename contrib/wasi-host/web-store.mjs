// This file is a part of Julia. License is MIT: https://julialang.org/license

// Page side of web-worker.mjs. Guest fsync returns before IndexedDB commits.
// Await flush() for durability. Both flush() and clear() reject if any
// mount lacks a writer or a transaction fails. Each mount commits separately.
// A page that is already disappearing cannot wait for the worker.
export function connectStore(worker, onError = console.error) {
  const calls = new Map();
  let next = 0;
  let ended = false;
  function call(op, index) {
    if (ended) return Promise.reject(new Error('worker has ended'));
    return new Promise((resolve, reject) => {
      const id = ++next;
      calls.set(id, { resolve, reject });
      worker.postMessage({ type: 'store', op, index, id });
    });
  }
  function message({ data }) {
    if (data.type === 'exit' || data.type === 'error') return dispose();
    if (data.type !== 'store') return;
    const c = calls.get(data.id);
    if (!c) return;
    calls.delete(data.id);
    if (data.error) c.reject(new Error(data.error));
    else c.resolve(data.result);
  }
  const pagehide = () => call('checkpoint').catch(onError);
  const hide = () => { if (document.hidden) pagehide(); };
  function dispose() {
    ended = true;
    for (const c of calls.values()) c.reject(new Error('worker has ended'));
    calls.clear();
    worker.removeEventListener('message', message);
    worker.removeEventListener('error', dispose);
    document.removeEventListener('visibilitychange', hide);
    window.removeEventListener('pagehide', pagehide);
  }
  worker.addEventListener('message', message);
  worker.addEventListener('error', dispose);
  document.addEventListener('visibilitychange', hide);
  window.addEventListener('pagehide', pagehide);
  navigator.storage?.persist?.().catch(onError);
  return { flush: () => call('flush'), stats: () => call('stats'), clear: () => call('clear'),
    exportTar: (index = 0) => call('export', index), dispose };
}
