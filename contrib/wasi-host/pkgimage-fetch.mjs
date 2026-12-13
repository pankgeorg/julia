// This file is a part of Julia. License is MIT: https://julialang.org/license

import { Desc, E, FT, KIND, POLL, unsigned } from './kernel.mjs';
import { canonical } from './pkgimage-graph.mjs';
import { indexBytes, indexLimit, indexType } from './pkgimage-index.mjs';
import { registry } from './pkgimage-registry.mjs';
import { readPackageBundle } from './pkgimage-web.mjs';
import { sha256, string, uint, unhex, utf8 } from './pkgimage-wire.mjs';

const route = '/julia-pkgimages/v1/';
const now = () => Math.floor(Date.now() / 1000);

export function publicRequest(catalog, bytes) {
  const fields = string(bytes).split('\0');
  if (fields.pop() !== '' || fields.length % 5 || !fields.length) throw Error('invalid coordinates');
  const packages = [];
  let root;
  for (let i = 0; i < fields.length; i += 5) {
    const [name, id, tree, version, source] = fields.slice(i, i + 5);
    const uuid = id.replaceAll('-', '');
    root = registry.find(p => p.uuid === uuid && p.tree === tree && p.version === version &&
      p.name === name && p.source === source && !p.library);
    if (!root) throw Error('unreviewed package');
    packages.push({ uuid: root.uuid, tree: root.tree });
  }
  if (!['PCLeaf', 'WorldPkg'].includes(root.name)) throw Error('unsupported root');
  packages.sort((a, b) => a.uuid < b.uuid ? -1 : 1);
  return { runtime: catalog.runtime, profile: 'default', package: root.uuid, packages };
}

export async function verifyIndex(index, publicKeySpki, runtime, request, minimumGeneration = 1, time = now()) {
  const spki = Uint8Array.from(atob(publicKeySpki), c => c.charCodeAt(0));
  const data = indexBytes(index);
  if (index.runtime !== runtime || index.request !== request || index.keyId !== await sha256(spki))
    throw Error('wrong package image identity');
  const key = await crypto.subtle.importKey('spki', spki, 'Ed25519', false, ['verify']);
  if (!await crypto.subtle.verify('Ed25519', key, unhex(index.signature, 64), data))
    throw Error('bad package image signature');
  if (index.expires <= time) throw Error('expired package image');
  if (index.generation < uint(minimumGeneration, Number.MAX_SAFE_INTEGER, 1)) throw Error('old generation');
}

// A generation identifies exactly one manifest, even when expiry is refreshed.
export function advance(previous, candidate) {
  if (!previous) return candidate;
  indexBytes(previous);
  if (candidate.runtime !== previous.runtime || candidate.request !== previous.request ||
      candidate.generation < previous.generation) throw Error('generation rollback');
  if (candidate.generation === previous.generation) {
    if (previous.manifest.sha256 !== candidate.manifest.sha256 ||
        previous.manifest.length !== candidate.manifest.length) throw Error('generation conflict');
    if (previous.keyId === candidate.keyId && previous.expires > candidate.expires) return previous;
  }
  return candidate;
}

async function body(response, type, signal) {
  if (response.headers.get('content-type')?.split(';')[0].trim().toLowerCase() !== type) {
    response.body?.cancel().catch(() => {});
    throw Error('unexpected package index media type');
  }
  const bytes = new Uint8Array(indexLimit);
  const reader = response.body.getReader();
  let length = 0;
  try {
    for (;;) {
      const { value, done } = await reader.read();
      signal.throwIfAborted();
      if (done) return JSON.parse(string(bytes.subarray(0, length)));
      if (value.length > bytes.length - length) throw Error('oversize package index');
      bytes.set(value, length);
      length += value.length;
    }
  } finally {
    reader.cancel().catch(() => {});
    reader.releaseLock();
  }
}

function delay(ms, signal) {
  signal.throwIfAborted();
  return new Promise((resolve, reject) => {
    const abort = () => { clearTimeout(timer); reject(signal.reason); };
    const timer = setTimeout(() => {
      signal.removeEventListener('abort', abort);
      resolve();
    }, ms);
    signal.addEventListener('abort', abort, { once: true });
  });
}

async function resolveIndex(base, input, key, config, fetchAsset, signal) {
  const lookup = new URL('index/' + input.runtime + '/' + key, base);
  let post = false, submitted = false;
  for (;;) {
    signal.throwIfAborted();
    const response = await fetchAsset(post ? new URL('build', base) : lookup, {
      signal, credentials: 'omit', cache: 'no-store', redirect: 'error', referrerPolicy: 'no-referrer',
      ...(post && { method: 'POST', headers: { 'content-type': 'application/json' }, body: JSON.stringify(input) }),
    });
    if (response.status === 200) return body(response, indexType, signal);
    const reply = await body(response, 'application/json', signal);
    if (response.status === 404 && reply.status === 'miss' && !submitted && config.build === true) {
      submitted = post = true;
      continue;
    }
    if (response.status !== 202 || reply.status !== 'pending' || reply.runtime !== input.runtime ||
        reply.request !== key || config.wait !== true) throw Error('package image unavailable');
    post = false;
    await delay(1000 * uint(Number(response.headers.get('retry-after')), 600, 1), signal);
  }
}

export async function fetchImage(config, input, offline, { boot, storage, state, fetchAsset = globalThis.fetch }, signal) {
  const base = new URL(route, globalThis.location?.origin ?? config.origin);
  if (base.hostname !== '127.0.0.1' || base.protocol !== 'http:') throw Error('expected loopback service');
  const { key } = await canonical(config.catalog, input);
  const { runtime } = input;
  const name = runtime + '-' + key;
  signal.throwIfAborted();
  const index = offline ? await state.read(name) : await resolveIndex(base, input, key, config, fetchAsset, signal);
  if (!index) throw Error('no local package index');
  await verifyIndex(index, config.publicKeySpki, runtime, key, config.minimumGeneration);
  signal.throwIfAborted();
  if (!offline) await state.save(name, index, signal);
  const bundle = await readPackageBundle({ base: new URL('sha256/', base), runtime, request: key,
    manifest: index.manifest }, { boot, signal, storage, offline, fetchAsset });
  advance(await state.read(name), index);
  signal.throwIfAborted();
  if (index.expires <= now()) throw Error('expired during transfer');
  return { bundle, index, name };
}

class Pending extends Desc {
  constructor(job) {
    super(KIND.PIPE, FT.STREAM);
    this.job = job;
    this.canWrite = false;
    job.users++;
  }
  poll() { return this.job.done && !this.checking ? POLL.IN : 0; }
  reserve(kernel, promise, signal, report) {
    this.checking = true;
    const finish = release => {
      if (!this.checking) return release?.();
      this.checking = false;
      this.unlock = release;
      kernel.notify();
    };
    signal.addEventListener('abort', () => {
      this.unlock?.();
      this.unlock = null;
      finish();
    }, { once: true });
    promise.then(finish, error => {
      finish();
      if (!signal.aborted) report?.(error);
    });
  }
  release() {
    this.controller?.abort();
    if (--this.job.users === 0) this.job.close();
  }
}

export function demandImages(config, options) {
  const { mount, signal, report } = options;
  const timeout = uint(config.timeout ?? 3000, 300000, 1);
  const jobs = new Map(), mounted = new Map();

  function submit(kernel, input, offline) {
    const id = JSON.stringify([input, offline]);
    let job = jobs.get(id);
    if (job) return kernel.alloc(new Pending(job)) + 2;
    const controller = new AbortController();
    const active = signal ? AbortSignal.any([signal, controller.signal]) : controller.signal;
    active.throwIfAborted();
    const timer = setTimeout(() => controller.abort(Error('package image timeout')), timeout);
    function finish(result) {
      if (job.done) return;
      clearTimeout(timer);
      active.removeEventListener('abort', cancel);
      job.done = true;
      job.result = result;
      kernel.notify();
    }
    const cancel = () => finish(null);
    job = { users: 0, done: false, deadline: performance.now() + timeout, close() {
      jobs.delete(id);
      if (!job.done) controller.abort();
    } };
    jobs.set(id, job);
    active.addEventListener('abort', cancel, { once: true });
    fetchImage(config, input, offline, options, active).then(finish, error => {
      finish(null);
      if (!active.aborted) report?.(error);
    });
    return kernel.alloc(new Pending(job)) + 2;
  }

  function collect(kernel, pending, mem, dest, capacity) {
    if (!(pending instanceof Pending) || !pending.poll() || !pending.job.result || signal?.aborted) return 0;
    const { bundle, index, name } = pending.job.result;
    const remaining = Math.ceil(pending.job.deadline - performance.now());
    if (remaining <= 0) return 0;
    if (!pending.controller) {
      pending.controller = new AbortController();
      const signals = [pending.controller.signal, AbortSignal.timeout(remaining)];
      if (signal) signals.push(signal);
      const guard = AbortSignal.any(signals);
      const acquired = options.state.acquire(name, index, guard);
      if (acquired instanceof Promise) {
        pending.reserve(kernel, acquired, guard, report);
        return 2;
      }
      pending.unlock = acquired;
    }
    const unlock = pending.unlock;
    if (!unlock) return 0;
    pending.unlock = null;
    try {
      return project(bundle, index, mem, dest, capacity);
    } finally {
      unlock();
    }
  }

  function project(bundle, index, mem, dest, capacity) {
    if (index.expires <= now()) return 0;
    const old = mounted.get(index.request);
    if (old) advance(old.index, index);
    const depot = old?.index.manifest.sha256 === index.manifest.sha256 ? old.depot :
      mount(bundle.caches(), index.manifest.sha256);
    const bytes = utf8(depot);
    if (bytes.length > unsigned(capacity)) return 0;
    mounted.set(index.request, { depot, index, lookup: bundle.lookup });
    mem.bytes(dest, bytes.length).set(bytes);
    return bytes.length + 2;
  }

  function lookup(...args) {
    for (const { lookup, index } of mounted.values()) {
      if (index.expires <= now()) continue;
      const n = lookup(...args);
      if (n) return n;
    }
    return 0;
  }

  lookup.io = (kernel, mem, req, length, dest, capacity) => {
    try {
      if (unsigned(length) > 4096) return -E.INVAL;
      const bytes = mem.bytes(req, length);
      if (bytes[0] !== 1) return -E.INVAL;
      if (bytes[1] === 0 && bytes.length === 2) return 2;
      if (bytes[1] === 1 && bytes.length > 3 && bytes[2] <= 1) {
        const offline = config.offline === true || (bytes[2] === 1 && config.offlineLoopback !== true);
        return submit(kernel, publicRequest(config.catalog, bytes.subarray(3)), offline);
      }
      if (bytes[1] === 2 && bytes.length === 6)
        return collect(kernel, kernel.get(new DataView(bytes.buffer, bytes.byteOffset).getUint32(2, true)), mem, dest, capacity);
    } catch (error) {
      report?.(error);
    }
    return -E.INVAL;
  };
  return lookup;
}
