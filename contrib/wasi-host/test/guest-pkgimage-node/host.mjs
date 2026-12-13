// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { CODE_INSTALL_IO, codeInstaller } from '../../code-install.mjs';
import { juliaHost } from '../../julia.mjs';
import { ExitStatus } from '../../kernel.mjs';
import { decodeChunk, decodeRecord } from '../../pkgimage-format.mjs';
import { localPackageImages } from '../../pkgimage-node.mjs';
import { instantiate } from '../../run.mjs';

const [exe, cache, pin, mode, admitted = cache] = process.argv.slice(2);
const probe = fileURLToPath(new URL('./probe.jl', import.meta.url));
const code = readFileSync(exe + '.wasm');
const enabled = mode !== 'disabled';
const shifted = mode.startsWith('shift-');
const witness = shifted || mode.startsWith('witness-');
const saved = witness || mode === 'tier' || mode === 'off';
const compile = mode.endsWith('tier') || mode === 'force' ? 'yes' : 'no';
const started = performance.now();
const admit = mode === 'data' || mode === 'force' ? null : localPackageImages(code);
const ready = performance.now();
const bootHash = admit ? ready - started : 0;
const packageImage = admit?.(pin + ':' + admitted);
const admission = admit ? performance.now() - ready : 0;
const julia = juliaHost({ fail(error) { throw error; } });
const hostExtra = { ...julia.imports };
let compiled = 0, instantiated = 0, installed = 0;
const results = [];
let boxIndex;
if (witness) {
  const dir = cache + '.wasm/';
  const r = decodeRecord('runtime', readFileSync(dir + 'runtime.bin'));
  const c = decodeChunk(readFileSync(dir + 'chunk-0.bin'));
  boxIndex = c.imports.findIndex(b => b.kind === 0 &&
    r.symbols[b.symbol].name === 'ijl_box_int' + r.target.pointerBits);
  assert.notEqual(boxIndex, -1);
}
if (enabled) {
  hostExtra.io = (op, p, n, q, m, token) => {
    if (op !== CODE_INSTALL_IO) return session.host.imports.io(op, p, n, q, m, token);
    const status = install(p, Number(n), q, Number(m), token);
    if (!status) {
      const reply = new DataView(x.memory.buffer, Number(q), Number(m));
      compiled += Number(reply.getBigUint64(0, true));
      instantiated += Number(reply.getBigUint64(8, true));
    }
    return status;
  };
}
const env = { PWD: process.cwd() };
for (const key of ['JULIA_DEPOT_PATH', 'JULIA_LOAD_PATH', 'HOME', 'TMPDIR', 'JULIA_PKG_OFFLINE', 'JULIA_PKG_SERVER',
  'http_proxy', 'https_proxy', 'all_proxy', 'no_proxy', 'HTTP_PROXY', 'HTTPS_PROXY', 'ALL_PROXY', 'NO_PROXY'])
  if (process.env[key]) env[key] = process.env[key];
if (mode === 'force') env.JULIA_WASM_COMPILE_ALL = 'PCLeaf';
const session = instantiate(code, {
  args: [exe, '--startup-file=no', '--pkgimages=existing', '--compiled-modules=existing',
    '--compile=' + compile, probe, mode, cache],
  env,
  packageImage, processes: false, installCode: enabled, hostExtra,
});
const x = session.instance.exports;
const table = x.__indirect_function_table;
const initial = Number(table.length);
if (shifted) table.grow(session.is64 ? 11n : 11);
const base = Number(table.length);
const install = codeInstaller(() => x, session.is64, {
  reportError(error) { console.error(error.message); },
  instantiate(module, imports) {
    ++installed;
    if (witness) {
      const box = imports.jit[boxIndex];
      assert.equal(typeof box, 'function');
      imports.jit[boxIndex] = value => { results.push(Number(value)); return box(value); };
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
  const slots = Number(table.length) - base;
  console.log(JSON.stringify({ mode, initial, base, slots, installed, results, bootHash, admission, compiled, instantiated }));
  if (witness) assert.deepEqual(results, [333833500, 333833500]);
  assert.equal(base - initial, shifted ? 11 : 0);
  if (saved) {
    assert.equal(installed, 1);
    assert.equal(slots, 2);
  } else if (mode === 'force') {
    assert.ok(installed > 0);
  } else {
    assert.equal(slots, 0);
  }
} finally {
  julia.dispose();
  session.dispose();
}
