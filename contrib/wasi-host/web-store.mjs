// This file is a part of Julia. License is MIT: https://julialang.org/license

import { CarrierCache } from './web-carriers.mjs';
import { PackageImageCache } from './pkgimage-web-cache.mjs';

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
      try { worker.postMessage({ type: 'store', op, index, id }); }
      catch (error) { calls.delete(id); reject(error); }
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

function packageWorker(blobWorker) {
  const entry = new URL('./page-worker.mjs', import.meta.url);
  let worker;
  if (blobWorker) {
    const source = `
      const ready = import(${JSON.stringify(entry.href)});
      ready.catch(error => postMessage({ type: 'error', message: String(error.stack ?? error) }));
      self.onmessage = event => ready.then(() => self.onmessage(event), () => {});
    `;
    const url = URL.createObjectURL(new Blob([source], { type: 'text/javascript' }));
    try { worker = new Worker(url); }
    finally { URL.revokeObjectURL(url); }
  } else {
    worker = new Worker(entry, { type: 'module' });
  }
  worker.addEventListener('message', async ({ data }) => {
    if (data.type !== 'digest') return;
    try {
      const digest = await crypto.subtle.digest('SHA-256', data.bytes);
      worker.postMessage({ type: 'digest-result', id: data.id, digest }, [digest]);
    } catch (error) {
      worker.postMessage({ type: 'digest-result', id: data.id, error: String(error) });
    }
  });
  return worker;
}

export function browserStorage({ packaging, cacheName, onError = console.error }) {
  packaging = new URL(packaging, document.baseURI).href;
  const cache = cacheName == null ? null : new CarrierCache(packaging, cacheName);
  let worker, home;

  async function call(op, ...args) {
    if (!home) throw new Error('no active worker');
    return home[op](...args);
  }

  return {
    openWorker({ blobWorker = false, reportMemory = false } = {}) {
      if (worker) throw new Error('a worker is already open');
      worker = packageWorker(blobWorker);
      home = connectStore(worker, onError);
      worker.postMessage({ type: 'load-package', packaging, cacheName, reportMemory });
      return worker;
    },
    flush: () => call('flush'),
    stats: () => call('stats'),
    clear: () => call('clear'),
    exportTar: (index = 0) => call('exportTar', index),
    cacheBytes: async () => cache ? cache.bytes(packaging) : 0,
    clearCache: async () => cache ? cache.clear() : false,
    packageCacheUsage: runtime => new PackageImageCache(runtime).usage(),
    clearPackageCache: runtime => new PackageImageCache(runtime).clear(),
    estimate: async () => navigator.storage?.estimate?.() ?? null,
    async downloadHome(filename, index = 0) {
      const blob = new Blob([await call('exportTar', index)], { type: 'application/x-tar' });
      const link = document.createElement('a');
      link.href = URL.createObjectURL(blob);
      link.download = filename;
      link.click();
      setTimeout(() => URL.revokeObjectURL(link.href), 60000);
    },
    stop() {
      home?.dispose();
      worker?.terminate();
      home = worker = null;
    },
  };
}
