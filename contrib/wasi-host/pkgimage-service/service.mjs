// This file is a part of Julia. License is MIT: https://julialang.org/license

import { createServer } from 'node:http';
import { hash } from '../pkgimage-emit.mjs';
import { uint } from '../pkgimage-wire.mjs';
import { resolve } from '../pkgimage-builder/graph.mjs';
import { blobType, indexType } from './index.mjs';

export const route = '/julia-pkgimages/v1/';
export const bodyLimit = 4096;
const indexRoute = new RegExp('^' + route + 'index/([0-9a-f]{64})/([0-9a-f]{64})$');
const blobRoute = new RegExp('^' + route + 'sha256/([0-9a-f]{64})$');
const decoder = new TextDecoder('utf-8', { fatal: true, ignoreBOM: true });

function send(res, status, value, type = 'application/json', headers = {}) {
  const body = Buffer.isBuffer(value) ? value : Buffer.from(JSON.stringify(value));
  res.writeHead(status, {
    'content-type': type,
    'content-length': body.length,
    'cache-control': 'no-store',
    'x-content-type-options': 'nosniff',
    ...headers,
  });
  res.end(body);
}

async function body(req) {
  if (Number(req.headers['content-length']) > bodyLimit) return;
  const chunks = [];
  let length = 0;
  for await (const chunk of req.iterator({ destroyOnReturn: false })) {
    length += chunk.length;
    if (length > bodyLimit) return;
    chunks.push(chunk);
  }
  return Buffer.concat(chunks, length);
}

function deadlines(capacity) {
  const entries = new Map();
  return {
    put(key, seconds) {
      entries.delete(key);
      if (entries.size === capacity) entries.delete(entries.keys().next().value);
      entries.set(key, performance.now() + seconds * 1000);
    },
    remaining(key) {
      const ms = entries.get(key) - performance.now();
      if (ms > 0) return Math.ceil(ms / 1000);
      entries.delete(key);
      return 0;
    },
  };
}

function identify(release, input) {
  const { root, requestRecord } = resolve(release, input);
  if (root.name !== 'PCLeaf' && root.name !== 'WorldPkg') throw Error('unsupported code-bearing root');
  return hash(requestRecord);
}

export function packageImageService({ release, queue, store, maxJobs = 4, startBurst = 4,
  startWindow = 10, retry = 1, failureDelay = 30, negativeTTL = 60, reportFailure = () => {} }) {
  uint(maxJobs, 16, 1);
  uint(startBurst, 16, 1);
  for (const delay of [startWindow, retry, failureDelay, negativeTTL]) uint(delay, 600, 1);
  const { runtime } = release;
  if (queue.runtime !== runtime) throw Error('wrong service builder release');
  const pending = new Map();
  const failures = deadlines(32);
  const unsupported = deadlines(64);
  const starts = [];
  const stats = { submitted: 0, joined: 0, failed: 0, negativeHits: 0 };

  function retryResponse(res, status, delay, state, request) {
    send(res, status, { status: state, runtime, request }, undefined, { 'retry-after': String(delay) });
  }

  function state(res, request) {
    const record = store.index(runtime, request);
    if (record) {
      send(res, 200, record, indexType);
      return true;
    }
    if (pending.has(request)) {
      retryResponse(res, 202, retry, 'pending', request);
      return true;
    }
    const delay = failures.remaining(request);
    if (delay) {
      retryResponse(res, 503, delay, 'retry', request);
      return true;
    }
    return false;
  }

  async function build(req, res) {
    if (req.headers['content-type'] !== 'application/json' || req.headers['content-encoding']) {
      send(res, 415, { status: 'unsupported-media-type' }, undefined, { connection: 'close' });
      return;
    }
    const bytes = await body(req);
    if (!bytes) {
      send(res, 413, { status: 'too-large' }, undefined, { connection: 'close' });
      return;
    }
    let input;
    try {
      input = JSON.parse(decoder.decode(bytes));
    } catch {
      send(res, 400, { status: 'invalid-json' });
      return;
    }
    const submitted = hash(bytes);
    if (unsupported.remaining(submitted)) {
      stats.negativeHits++;
      send(res, 404, { status: 'unsupported' });
      return;
    }
    let request;
    try {
      request = identify(release, input);
    } catch {
      unsupported.put(submitted, negativeTTL);
      send(res, 404, { status: 'unsupported' });
      return;
    }

    if (pending.has(request)) stats.joined++;
    if (state(res, request)) return;
    if (pending.size >= maxJobs) {
      retryResponse(res, 429, retry, 'queue-full', request);
      return;
    }
    const now = performance.now();
    while (starts.length && starts[0] <= now) starts.shift();
    if (starts.length >= startBurst) {
      retryResponse(res, 429, Math.ceil((starts[0] - now) / 1000), 'rate-limited', request);
      return;
    }

    starts.push(now + startWindow * 1000);
    stats.submitted++;
    const task = Promise.resolve().then(() => queue.submit(input))
      .then(result => store.publish(runtime, request, result))
      .catch(() => {
        stats.failed++;
        failures.put(request, failureDelay);
        reportFailure('package image build or publication failed');
      })
      .finally(() => pending.delete(request));
    pending.set(request, task);
    retryResponse(res, 202, retry, 'pending', request);
  }

  async function handle(req, res) {
    if (req.socket.remoteAddress !== '127.0.0.1' ||
        req.headers.host !== '127.0.0.1:' + req.socket.localPort ||
        req.headers.authorization !== undefined || req.headers.cookie !== undefined) {
      send(res, 403, { status: 'forbidden' }, undefined, { connection: 'close' });
      return;
    }
    const index = indexRoute.exec(req.url);
    const digest = blobRoute.exec(req.url)?.[1];
    const isBuild = req.url === route + 'build';
    if (!index && !digest && !isBuild) {
      send(res, 404, { status: 'miss' });
      return;
    }
    const method = isBuild ? 'POST' : 'GET';
    if (req.method !== method) {
      send(res, 405, { status: 'method-not-allowed' }, undefined, { allow: method });
      return;
    }
    if (isBuild) return build(req, res);
    if (index && index[1] === runtime && state(res, index[2])) return;
    if (digest) {
      const bytes = store.read(digest);
      if (bytes) {
        send(res, 200, bytes, blobType, { 'cache-control': 'public, max-age=31536000, immutable' });
        return;
      }
    }
    send(res, 404, { status: 'miss' });
  }

  const server = createServer({
    maxHeaderSize: 8192, headersTimeout: 5000, requestTimeout: 5000, connectionsCheckingInterval: 1000,
    keepAliveTimeout: 2000,
  }, (req, res) => {
    handle(req, res).catch(() => {
      if (!res.destroyed && !res.headersSent) send(res, 503, { status: 'unavailable' });
      else res.destroy();
    });
  });
  server.maxConnections = 32;
  return {
    stats,
    async prewarm(input) {
      const request = identify(release, input);
      return store.publish(runtime, request, await queue.submit(input), { advance: true });
    },
    async listen(port) {
      await new Promise((resolve, reject) => {
        server.once('error', reject);
        server.listen(port, '127.0.0.1', () => {
          server.removeListener('error', reject);
          resolve();
        });
      });
      return 'http://127.0.0.1:' + server.address().port;
    },
    async close() {
      if (server.listening) await new Promise((resolve, reject) =>
        server.close(error => error ? reject(error) : resolve()));
      await Promise.all(pending.values());
    },
  };
}
