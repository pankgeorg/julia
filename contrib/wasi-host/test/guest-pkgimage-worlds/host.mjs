// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { readFileSync as read, globSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { CODE_INSTALL_IO, codeInstaller } from '../../code-install.mjs';
import { juliaHost } from '../../julia.mjs';
import { ExitStatus } from '../../kernel.mjs';
import { decodeChunk, decodeRecord, encodeChunk, encodeRecord } from '../../pkgimage-format.mjs';
import { packageImage } from '../../pkgimage-load.mjs';
import { blob, hash } from '../../pkgimage-emit.mjs';
import { instantiate } from '../../run.mjs';

const [exe, mode] = process.argv.slice(2);
const probe = fileURLToPath(new URL('./probe.jl', import.meta.url));
const code = read(exe + '.wasm');
const runtimeRecord = read('runtime.bin');
function pair(name) {
  const cache = globSync(process.env.JULIA_DEPOT_PATH + '/compiled/*/' + name + '/*.ji')[0];
  const side = file => read(cache + '.wasm/' + file);
  const bytes = side('receipt.json');
  assert.equal(hash(bytes), read(name + '.pin', 'utf8').trim());
  const receipt = JSON.parse(bytes);
  assert.equal(hash(runtimeRecord), receipt.expectedRuntime);
  return { runtimeRecord, manifestRecord: side('manifest.bin'), requestRecord: side('request.bin'),
    ...receipt, ji: read(cache), chunks: receipt.chunks.map((_, i) => side('chunk-' + i + '.bin')) };
}
const dependency = pair('WorldDep');
const input = { ...pair('WorldPkg'), dependency };
const runtime = decodeRecord('runtime', runtimeRecord);
assert.deepEqual(runtime.code, blob(code));
if (mode === 'badroot') {
  const chunk = decodeChunk(input.chunks[1]);
  assert.equal(chunk.roots[1].kind, 2);
  chunk.roots[1].ordinal = 65536;
  input.chunks[1] = encodeChunk(chunk);
  const manifest = decodeRecord('manifest', input.manifestRecord);
  manifest.chunks = input.chunks.map(blob);
  input.manifestRecord = encodeRecord('manifest', manifest);
  input.expectedManifest = hash(input.manifestRecord);
}
const lookup = await packageImage(input);
if (mode === 'off') {
  await assert.rejects(packageImage({ ...input, dependency: null }), { code: 'DEPENDENCY' });
  const ji = Buffer.from(dependency.ji);
  ji[ji.length - 1] ^= 1;
  await assert.rejects(packageImage({ ...input, dependency: { ...dependency, ji } }), { code: 'HASH' });
  const peek = (mem, pair) => lookup(mem, pair.ji, 32, 0, 0, 0n);
  const mem = { bytes: ji => Buffer.from(hash(ji), 'hex') };
  assert.equal(peek(mem, input), 0);
  assert.equal(peek(mem, dependency), 0);
  assert.ok(peek(mem, input) > 0);
  assert.equal(peek({ ...mem }, input), 0);
}
const julia = juliaHost({ fail(error) { throw error; } });
const hostExtra = { ...julia.imports };
const env = { PWD: process.cwd() };
for (const key of ['JULIA_DEPOT_PATH', 'JULIA_LOAD_PATH', 'HOME', 'TMPDIR', 'JULIA_PKG_OFFLINE', 'JULIA_PKG_SERVER',
  'http_proxy', 'https_proxy', 'all_proxy', 'no_proxy', 'HTTP_PROXY', 'HTTPS_PROXY', 'ALL_PROXY', 'NO_PROXY'])
  if (process.env[key]) env[key] = process.env[key];
const online = mode === 'jit';
if (online) env.JULIA_WASM_COMPILE_ALL = 'WorldDep';
const results = [];
let installed = 0;
const selected = input.chunks.map(decodeChunk).filter(chunk =>
  !(mode === 'badroot' && chunk.roots.some(r => r.kind === 2)) &&
  !(mode === 'stale' && chunk.roots.some(r => r.kind === 3)));
hostExtra.io = (op, p, n, q, m, token) => op === CODE_INSTALL_IO ?
  install(p, Number(n), q, Number(m), token) : session.host.imports.io(op, p, n, q, m, token);
const session = instantiate(code, {
  args: [exe, '--startup-file=no', '--pkgimages=existing', '--compiled-modules=existing',
    '--compile=' + (online ? 'yes' : 'no'), probe, mode],
  env, packageImage: lookup, processes: false, installCode: true, hostExtra,
});
const x = session.instance.exports;
const table = x.__indirect_function_table;
if (mode === 'shift') table.grow(session.is64 ? 11n : 11);
const install = codeInstaller(() => x, session.is64, {
  reportError(error) { console.error(error.message); },
  instantiate(module, imports) {
    const i = installed++;
    if (!online && i < selected.length) {
      const chunk = selected[i];
      const index = chunk.imports.findIndex(b => b.kind === 0 &&
        runtime.symbols[b.symbol].name === 'ijl_box_int' + runtime.target.pointerBits);
      const box = imports.jit[index];
      imports.jit[index] = value => { results.push([chunk.entries[0].ordinal, Number(value)]); return box(value); };
    }
    new WebAssembly.Instance(module, imports);
  },
});
try {
  x.engine_stack(session.is64 ? 20971520n : 20971520);
  julia.attach(session.instance, session.module, session.moduleName);
  try {
    await WebAssembly.promising(x._start)();
  } catch (e) {
    if (!(e instanceof ExitStatus && e.code === 0)) throw e;
  }
  await session.sys.drainOutput();
  if (!online) {
    assert.equal(installed, selected.length);
    const boxes = ordinal => results.filter(([id]) => id === ordinal).map(([, value]) => value);
    assert.deepEqual(boxes(6), [33]);
    assert.deepEqual(boxes(8), mode === 'badroot' ? [] : [22, 72]);
    assert.deepEqual(boxes(10), mode === 'stale' ? [] : [5, 15, 26, -1, -2, 7, 17, 28, -3, 7, 18]);
  }
} finally {
  julia.dispose();
  session.dispose();
  console.log(JSON.stringify({ mode, installed, results }));
}
