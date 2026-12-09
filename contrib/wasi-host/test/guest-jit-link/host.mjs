// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { instantiate } from '../../run.mjs';
import { juliaHost } from '../../julia.mjs';
import { ExitStatus } from '../../kernel.mjs';
import { CODE_INSTALL_IO, codeInstaller } from '../../code-install.mjs';

const [path, mode, action] = process.argv.slice(2);
const BUSY = 16;
const julia = juliaHost({ fail(error) { throw error; } });
const bytes = readFileSync(path);
const start = performance.now();
let session;
let failed = 0;
let retired = [];
let bindingsToPrevious = 0;
let installs = 0;
let install;
let currentCount = 0;
const reentrant = [];
const hostExtra = { ...julia.imports };
if (action === 'retry') {
  hostExtra.io = (...args) => {
    if (args[0] !== CODE_INSTALL_IO) return session.host.imports.io(...args);
    const request = new DataView(session.instance.exports.memory.buffer, Number(args[1]), Number(args[2]));
    currentCount = request.getUint32(12, true);
    install ??= codeInstaller(() => session.instance.exports, session.is64, {
      reportError: error => console.error(error.message),
      instantiate(module, imports) {
        const table = session.instance.exports.__indirect_function_table;
        const before = table.length;
        const reenter = session.instance.exports.runtime_reentrant_compile;
        if (reenter) reentrant.push(reenter());
        new WebAssembly.Instance(module, imports);
        ++installs;
        for (const fn of Object.values(imports.jit)) {
          if (typeof fn === 'function' && retired.includes(fn))
            throw new Error('an import resolved to a retired function');
        }
        if (action === 'retry' && failed === 0) {
          for (let i = Number(before) - currentCount; i < Number(before); ++i)
            retired.push(table.get(session.is64 ? BigInt(i) : i));
          ++failed;
          throw new WebAssembly.LinkError('injected instantiation failure');
        }
        for (const fn of Object.values(imports.jit)) {
          if (typeof fn === 'function' && installed.has(fn)) ++bindingsToPrevious;
        }
        for (let i = initialSlots; i < Number(table.length); ++i) {
          const fn = table.get(session.is64 ? BigInt(i) : i);
          if (typeof fn === 'function') installed.add(fn);
        }
      },
    });
    return install(args[1], Number(args[2]), args[3], Number(args[4]), args[5]);
  };
}

const installed = new Set();
session = instantiate(bytes, {
  args: mode === 'control' ? [path, action ?? 'run'] : [path, '--compile=min', '-g0', '--', action ?? 'run'], env: { PWD: process.cwd() }, hostExtra,
  installCode: action !== 'legacy', processes: false, preopens: [],
});
const { instance } = session;
const table = instance.exports.__indirect_function_table;
const initialSlots = Number(table?.length ?? 0);
if (mode !== 'control') {
  instance.exports.engine_stack(session.is64 ? 8388608n : 8388608);
  julia.attach(instance, session.module, session.moduleName);
}
// One interrupt for each arming of the fixture (methods.cpp), delivered while it waits at a yield.
let lastArmed = 0;
const interrupter = action === 'interrupt' ? setInterval(() => {
  const armed = instance.exports.runtime_interrupt_armed();
  if (armed !== 0 && armed !== lastArmed) {
    lastArmed = armed;
    instance.exports.interrupt();
  }
}, 2) : null;
try {
  try {
    await WebAssembly.promising(instance.exports._start)();
  } catch (error) {
    if (!(error instanceof ExitStatus && error.code === 0)) throw error;
  }
  if (action === 'retry') {
    assert.equal(failed, 1);
    assert.ok(installs >= 2);
    assert.ok(retired.every(fn => typeof fn === 'function'));
    for (let i = initialSlots; i < initialSlots + retired.length; ++i)
      assert.equal(table.get(session.is64 ? BigInt(i) : i), null);
    if (mode === 'methods') {
      assert.ok(bindingsToPrevious >= 1, 'no direct import of an installed method');
      assert.ok(reentrant.length >= 2 && reentrant.every(status => status === BUSY),
        `re-entrant compilation during installation was not refused: ${reentrant}`);
    }
  }
  if (action === 'exhausted') assert.equal(Number(table.length), initialSlots);
  console.log(JSON.stringify({mode, action, failed, installs, bindingsToPrevious, reentrant,
    retired: retired.length, elapsed_ms: performance.now() - start}));
} finally {
  if (interrupter) clearInterval(interrupter);
  julia.dispose();
  session.kernel.stop();
  await session.sys.drainOutput();
  session.dispose();
}
