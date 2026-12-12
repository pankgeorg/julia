// This file is a part of Julia. License is MIT: https://julialang.org/license

import { MemFS } from '../../memfs.mjs';
import { webSystem } from '../../web.mjs';

async function fetchFrom(options, url) {
  const sys = webSystem({ fs: new MemFS(), ...options });
  try {
    const response = await sys.fetch(new URL(url), {});
    if (!response.ok) throw new Error(`unexpected status ${response.status}`);
    return await response.text();
  } finally {
    sys.dispose();
  }
}

async function rejects(promise, match) {
  try {
    await promise;
  } catch (error) {
    if (error instanceof TypeError && (match === undefined || match.test(error.message))) return;
    throw error;
  }
  throw new Error('download unexpectedly succeeded');
}

async function returns(promise, expected) {
  const actual = await promise;
  if (actual !== expected) throw new Error(`expected ${expected}, got ${actual}`);
}

export async function run(test, origin) {
  const foreign = origin.replace('localhost', '127.0.0.1');
  const prefix = '/download-check';
  const upstream = 'https://example.invalid';
  const upstreamURL = upstream + '/body?query=1';
  const invalidOrigin = /proxy must be same-origin and use HTTP\(S\)/;
  if (test === 'opaque-proxy') {
    if (location.origin !== 'null') throw new Error('expected a location with a serialized opaque origin');
    await rejects(fetchFrom({ downloadProxy: { [upstream]: 'data:,unexpected' } }, upstreamURL), invalidOrigin);
    return;
  }
  if (location.protocol !== 'blob:' || foreign === origin) throw new Error('expected a blob worker on localhost');
  if (test === 'blob-proxy') {
    await returns(fetchFrom({ downloadProxy: { [upstream]: prefix } }, upstreamURL), prefix + '/body?query=1');
    await returns(fetchFrom({ downloadProxy: { [upstream]: origin + prefix } }, upstreamURL), prefix + '/body?query=1');
    await rejects(fetchFrom({ downloadProxy: { [upstream]: foreign + prefix } }, upstreamURL), /proxy must be same-origin/);
  } else if (test === 'ambiguous-proxy') {
    for (const path of [prefix + '%2fextra', prefix + ';extra', prefix + '//extra']) {
      await rejects(fetchFrom({ downloadProxy: { [upstream]: path } }, upstreamURL), /ambiguous download proxy prefix/);
    }
  } else if (test === 'non-http-proxy') {
    await rejects(fetchFrom({ downloadProxy: { [upstream]: location.href } }, upstream + '/body'), invalidOrigin);
  } else if (test === 'download-origin') {
    const opts = { downloadOrigin: origin, downloadProxy: { [upstream]: origin + prefix } };
    await returns(fetchFrom(opts, origin + prefix + '/body'), prefix + '/body');
    await returns(fetchFrom(opts, upstreamURL), prefix + '/body?query=1');
    await rejects(fetchFrom(opts, origin + prefix + '/redirect'));
    await rejects(fetchFrom(opts, foreign + prefix + '/body'), /outside the configured origin/);
    await returns(fetchFrom({}, origin + prefix + '/redirect'), prefix + '/body');
  } else {
    throw new Error(`unknown download check ${test}`);
  }
}
