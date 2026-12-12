// This file is a part of Julia. License is MIT: https://julialang.org/license

import { createReadStream } from 'node:fs';
import { readFile, stat } from 'node:fs/promises';
import { join } from 'node:path';
import { once } from 'node:events';
import { setTimeout as sleep } from 'node:timers/promises';

const size = 100_000_000;
const block = Buffer.alloc(65536, 0x5a);
const fixture = process.env.WEB_PKG_FIXTURE;
let revision = 1;
let parallel = 0;
const stalls = new Map();
let redirectHits = 0;
let servedFallback = false;

export default async function handle(req, res, url) {
  const path = url.pathname;
  if (!path.startsWith('/fixture/')) return false;
  const name = path.slice('/fixture/'.length);
  if (name === 'cache-listing' && !servedFallback) {
    servedFallback = true;
    const html = '<!doctype html><title>Fallback</title>';
    res.writeHead(200, {
      'Content-Type': 'text/html',
      'Content-Length': Buffer.byteLength(html),
      'Cache-Control': 'max-age=86400',
      'Last-Modified': new Date(Date.now() - 150 * 86400_000).toUTCString(),
      ETag: '"fallback"',
    });
    res.end(html);
    return true;
  }
  res.setHeader('Cache-Control', 'no-store');
  if (name === 'redirect') {
    res.writeHead(302, { Location: 'body' });
    res.end();
  } else if (name === 'body') {
    const data = Buffer.from('local response\n');
    const credentials = ['authorization', 'proxy-authorization', 'cookie', 'cookie2']
      .filter((header) => req.headers[header] !== undefined);
    res.writeHead(200, { 'Content-Length': data.length, 'X-Reply': req.headers['x-fixture'] ?? 'none',
      'X-Credentials': credentials.join(',') || 'none' });
    res.end(req.method === 'HEAD' ? undefined : data);
  } else if (name === 'stall') {
    const id = url.searchParams.get('id');
    res.once('close', () => stalls.set(id, res.writableEnded ? 'ended' : 'aborted'));
    stalls.set(id, 'waiting');
    await sleep(2000);
    if (!res.destroyed) res.end('late');
  } else if (name === 'stall-state') {
    res.end(stalls.get(url.searchParams.get('id')) ?? 'unseen');
  } else if (name === 'mapped-redirect') {
    res.writeHead(302, { Location: '/fixture/redirect-target' });
    res.end();
  } else if (name === 'redirect-target') {
    redirectHits++;
    res.end();
  } else if (name === 'redirect-hits') {
    res.end(String(redirectHits));
  } else if (name === 'wide') {
    res.writeHead(200, { 'Content-Length': '4295032832' });
    res.end();
  } else if (name === 'drop') {
    res.writeHead(200, { 'Content-Length': 10240 });
    res.write('partial');
    await sleep(100);
    res.destroy();
  } else if (name === 'large') {
    res.writeHead(200, { 'Content-Length': size });
    const closed = new AbortController();
    res.once('close', () => closed.abort());
    for (let left = size; left > 0 && !res.destroyed; left -= block.length) {
      if (!res.write(block.subarray(0, Math.min(left, block.length)))) {
        await once(res, 'drain', { signal: closed.signal }).catch(() => {});
      }
    }
    res.end();
  } else if (name === 'parallel') {
    const overlapped = ++parallel === 2;
    await sleep(300);
    res.end(overlapped || parallel === 2 ? 'overlapped' : 'serialized');
    parallel--;
  } else if (name === 'unmirrored.tar.gz') {
    console.error('fixture: GET proxy artifact');
    const file = join(fixture, name);
    res.writeHead(200, { 'Content-Length': (await stat(file)).size });
    createReadStream(file).pipe(res);
  } else if (name === 'advance') {
    revision = 2;
    res.end();
  } else if (name === 'cache-listing' || name === 'registries' || /^registries\.(conservative|eager)$/.test(name)) {
    res.end(await readFile(join(fixture, `listing-${revision}`)));
  } else if (/^(registry\/[0-9a-f-]{36}|package\/[0-9a-f-]{36}|artifact)\/[0-9a-f]{40}$/.test(name)) {
    const file = join(fixture, name);
    const info = await stat(file).catch(() => null);
    if (info) {
      console.error(`fixture: GET ${name} (${info.size} bytes)`);
      res.writeHead(200, { 'Content-Length': info.size });
      createReadStream(file).pipe(res);
    } else {
      res.writeHead(404);
      res.end();
    }
  } else {
    res.writeHead(404);
    res.end('not found');
  }
  return true;
}
