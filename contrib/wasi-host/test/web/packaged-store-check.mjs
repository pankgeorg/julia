// This file is a part of Julia. License is MIT: https://julialang.org/license

import { browserStorage } from '../../web-store.mjs';

const query = new URLSearchParams(location.search);
const relay = query.has('relay');
const forceDigest = query.has('force-digest');
const packaging = new URL('/package/packaging.json', location.href);
const post = (path, body) => fetch(new URL(path, location.href), { method: 'POST', body });
const check = (ok, message) => { if (!ok) throw new Error(message); };

// The fetch stays blocked until the worker has received the early requests.
function delayPackaging() {
  const fetchAsset = globalThis.fetch;
  globalThis.fetch = async (url, init) => {
    if (new URL(url).pathname === '/package/packaging.json') {
      await new Promise((resolve) => {
        const ops = [];
        function gate({ data }) {
          if (data.type === 'store') ops.push({ id: data.id, op: data.op });
          if (data.type !== 'release-packaging') return;
          self.removeEventListener('message', gate);
          postMessage({ type: 'packaging-released', ops });
          resolve();
        }
        self.addEventListener('message', gate);
        postMessage({ type: 'packaging-blocked' });
      });
    }
    return fetchAsset(url, init);
  };
}

const store = browserStorage({ packaging });
let code = 1;
try {
  if (relay) check(self.origin === 'null' && crypto.subtle, 'expected a secure document on an opaque origin');
  const original = URL.createObjectURL;
  URL.createObjectURL = (blob) => original(new Blob([
    relay ? (forceDigest ? "Object.defineProperty(globalThis, 'crypto', { value: undefined });\n" : '')
      : `(${delayPackaging})();\n`,
    blob,
  ], { type: blob.type }));
  let worker;
  try { worker = store.openWorker({ blobWorker: true }); }
  finally { URL.createObjectURL = original; }

  const replies = new Map();
  const digests = [];
  let earlyStats;
  let ops;
  const config = { args: ['packaged-guest'], persist: [{ path: '/home', name: 'packaged-test' }] };
  await new Promise((resolve, reject) => {
    worker.addEventListener('error', (event) => reject(new Error(event.message)));
    worker.addEventListener('message', ({ data }) => {
      if (data.type === 'error') reject(new Error(data.message));
      else if (data.type === 'digest') digests.push(data.bytes.byteLength);
      else if (data.type === 'packaging-blocked') {
        earlyStats = store.stats();
        earlyStats.catch(reject);
        window.dispatchEvent(new Event('pagehide'));
        worker.postMessage({ type: 'release-packaging' });
      } else if (data.type === 'packaging-released') ops = data.ops;
      else if (data.type === 'loader-ready') worker.postMessage({ type: 'start', config });
      else if (data.type === 'store') replies.set(data.id, data);
      else if (data.type === 'started') resolve();
    });
  });

  let deadline;
  const timely = new Promise((_, reject) => {
    deadline = setTimeout(() => reject(new Error('home stats still pending after startup')), 5000);
  });
  const stats = await Promise.race([relay ? store.stats() : earlyStats, timely])
    .finally(() => clearTimeout(deadline));
  check(stats.length === 1 && stats[0].files === 1, 'packaged file missing from the mounted home');
  if (relay) {
    const pkg = await (await fetch(packaging)).json();
    const sizes = [pkg.code.size, Object.values(pkg.chunks)[0].length, pkg.fs.parts[0].length];
    check(sizes.every((size) => digests.includes(size)), `missing relay digest: ${digests}`);
    await post('/log', `SHA-256 relay verified split code, image chunk and file part (${forceDigest ? 'worker WebCrypto disabled' : 'natural fallback'})`);
  } else {
    check(ops.map(({ op }) => op).join(',') === 'stats,checkpoint', 'expected both requests before metadata arrived');
    await store.stats();
    const checkpoint = replies.get(ops[1].id);
    check(checkpoint && !checkpoint.error, 'early page-hide checkpoint did not complete');
    await post('/log', 'Early stats and page-hide checkpoint completed after delayed packaging');
  }
  code = 0;
} catch (error) {
  await post('/log', `FAIL: ${error.stack ?? error}`);
} finally {
  store.stop();
  await post('/done', JSON.stringify({ code }));
}
