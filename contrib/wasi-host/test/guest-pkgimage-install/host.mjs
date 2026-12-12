// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { instantiate } from '../../run.mjs';
import { juliaHost } from '../../julia.mjs';
import { ExitStatus } from '../../kernel.mjs';
import { CODE_INSTALL_IO, codeInstaller } from '../../code-install.mjs';

const [exe, mode, cache] = process.argv.slice(2);
const receipt = JSON.parse(readFileSync('receipt.json'));
function load(file, ref) {
  const b = readFileSync(file);
  assert.equal(b.length, ref.length);
  assert.equal(createHash('sha256').update(b).digest('hex'), ref.sha256);
  return b;
}
const code = load(exe + '.wasm', receipt.code);
load(cache, receipt.ji);
const julia = juliaHost({ fail(error) { throw error; } });
const retry = mode === 'rollback', failed = retry || mode === 'compete' || mode === 'redefine';
const session = instantiate(code, {
  args: [exe, '--startup-file=no', '--pkgimages=existing', '--compiled-modules=strict',
    retry || mode === 'shift' ? '--compile=yes' : '--compile=no', fileURLToPath(new URL('./probe.jl', import.meta.url)), mode],
  env: { ...process.env, PI_MODE: mode, PWD: process.cwd(), JULIA_WASM_TIER_LOOPS: '0',
    JULIA_WASM_TIER_THRESHOLD: '1000000', JULIA_WASM_COMPILE_ALL: 'PIProbe' },
  processes: false, installCode: false,
  hostExtra: { ...julia.imports, io(op, p, n, q, m, token) {
    if (op !== CODE_INSTALL_IO) return session.host.imports.io(op, p, n, q, m, token);
    return install(p, Number(n), q, Number(m), token);
  } },
});
const x = session.instance.exports;
const table = x.__indirect_function_table;
const initial = BigInt(table.length);
if (mode === 'shift') table.grow(11n);
const base = BigInt(table.length);
let installed = 0, jit = 0, boxed = 0;
const install = codeInstaller(() => x, true, {
  reportError(error) { console.error(error.message); },
  instantiate(module, imports) {
    if (x.pi_reenter()) {
      ++installed;
      const box = imports.jit[2];
      imports.jit[2] = value => { ++boxed; return box(value); };
      new WebAssembly.Instance(module, imports);
      assert.equal(BigInt(table.length), base + BigInt(2 * installed));
      if (retry && installed === 2) throw new WebAssembly.LinkError('injected failure after chunk two');
    } else {
      ++jit;
      new WebAssembly.Instance(module, imports);
    }
  },
});
const hex = str => Buffer.from(str, 'hex');
function put(i, bytes) {
  const p = x.pi_input(i, bytes.length);
  bytes.copy(Buffer.from(x.memory.buffer, Number(p), bytes.length));
}
function id(str) { return Buffer.concat([hex(str.slice(0, 16)).reverse(), hex(str.slice(16)).reverse()]); }
try {
  x.engine_stack(20971520n);
  julia.attach(session.instance, session.module, session.moduleName);
  put(2, hex(receipt.R + receipt.K + receipt.ji.sha256));
  put(3, hex(receipt.identityAbi));
  put(4, id(receipt.provider.uuid));
  put(5, id(receipt.provider.buildId));
  put(6, Buffer.from([receipt.flags]));
  receipt.chunks.forEach((ref, i) => {
    put(i, load('chunk-' + i, ref));
    put(i + 7, hex(ref.sha256));
  });
  try {
    await WebAssembly.promising(x._start)();
  } catch (e) {
    if (!(e instanceof ExitStatus && e.code === 0)) throw e;
  }
  await session.sys.drainOutput();
  const charged = x.pi_charged(), retired = x.pi_retired();
  assert.equal(BigInt(table.length), base + BigInt(charged));
  assert.equal(installed, mode === 'exhaust' ? 0 : 2);
  if (failed) {
    assert.equal(retired, 4);
    for (let i = 0n; i < 4n; i++) assert.equal(table.get(base + i), null);
    assert.ok(retry ? jit > 0 && charged > retired : jit === 0 && charged === retired);
    assert.equal(boxed, 0);
  } else if (mode === 'exhaust') {
    assert.equal(charged, 65533);
    assert.equal(retired, charged);
  } else {
    assert.equal(retired, 0);
    assert.ok(mode === 'shift' ? charged > 4 : charged === 4);
    assert.ok(boxed >= 5);
    // Under --compile=yes the guest counts no compiler request for the installed entries;
    // only the redefinition reaches the compiler.
    assert.ok(mode === 'shift' ? jit > 0 : jit === 0);
  }
  console.log({ mode, initial, base, installed, jit, boxed, charged, retired });
} finally {
  julia.dispose();
  session.dispose();
}
