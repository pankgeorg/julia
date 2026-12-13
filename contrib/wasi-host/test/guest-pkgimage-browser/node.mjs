// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { readFileSync as read } from 'node:fs';
import { resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { ExitStatus } from '../../kernel.mjs';
import { juliaHost } from '../../julia.mjs';
import { instantiate } from '../../run.mjs';
import { blob } from '../../pkgimage-emit.mjs';
import { decodeRecord } from '../../pkgimage-format.mjs';
import { packageImage } from '../../pkgimage-load.mjs';
import { witness } from './witness.mjs';

const [exe, name] = process.argv.slice(2);
const { pin, boxes, traces } = JSON.parse(read('public/config.json'))[name];
function bytes(ref) {
  const result = read('public/blobs/' + ref.sha256);
  assert.deepEqual(blob(result), ref);
  return result;
}
const bundle = JSON.parse(bytes(pin.manifest));
const code = read(exe + '.wasm');
const runtimeRecord = bytes(bundle.runtime);
assert.deepEqual(decodeRecord('runtime', runtimeRecord).code, blob(code));
function pair(entry) {
  const manifestRecord = bytes(entry.image);
  const manifest = decodeRecord('manifest', manifestRecord);
  const ji = read('depot/' + entry.ji);
  assert.deepEqual(ji, bytes(manifest.ji));
  return { manifestRecord, requestRecord: bytes(entry.request), ji, chunks: manifest.chunks.map(bytes) };
}
const lookup = await packageImage({ runtimeRecord, ...pair(bundle),
  dependency: bundle.dependency && pair(bundle.dependency), expectedRuntime: pin.runtime,
  expectedRequest: bundle.request.sha256, expectedManifest: bundle.image.sha256 });
const env = { PWD: process.cwd(), JULIA_WASI_NO_SPAWN: '1' };
for (const key of ['JULIA_DEPOT_PATH', 'JULIA_LOAD_PATH', 'HOME', 'TMPDIR', 'JULIA_PKG_OFFLINE', 'JULIA_PKG_SERVER',
  'http_proxy', 'https_proxy', 'all_proxy', 'no_proxy', 'HTTP_PROXY', 'HTTPS_PROXY', 'ALL_PROXY', 'NO_PROXY'])
  env[key] = process.env[key];
const probe = fileURLToPath(new URL('./probe.jl', import.meta.url));
const args = [exe, '--startup-file=no', '--compile=no', '--compiled-modules=existing', '--pkgimages=existing',
  probe, name, 'code', resolve('depot', bundle.ji)];
if (bundle.dependency) args.push(resolve('depot', bundle.dependency.ji));
const julia = juliaHost({ fail(error) { throw error; } });
const check = witness(boxes);
const session = instantiate(code, { args, env, processes: false, packageImage: lookup, hostExtra: julia.imports });
try {
  const x = session.instance.exports;
  x.engine_stack(session.is64 ? 20971520n : 20971520);
  julia.attach(session.instance, session.module, session.moduleName);
  try {
    await WebAssembly.promising(x._start)();
  } catch (e) {
    if (!(e instanceof ExitStatus && e.code === 0)) throw e;
  }
  await session.sys.drainOutput();
  console.log('Node', name, JSON.stringify(check(traces)));
} finally {
  julia.dispose();
  session.dispose();
}
