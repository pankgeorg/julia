// This file is a part of Julia. License is MIT: https://julialang.org/license

// Runs the exceptions fixture (eh.cpp) linked into the worlds fixture. The guest reads
// eh.jl and frames.jl from /eh and Base's sources from /base. While it installs code, the
// host asks the guest what to do (eh_install_action): 0 install, 1 refuse the module,
// 2 deliver an interrupt and install. It interrupts once for each new value of
// eh_interrupt_armed, delivered while the guest yields, and at every tick while it is -1. ENGINE_STACK_KIB sets the engine
// stack size the guest is told (Node's own sizes are given on its command line).
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { instantiate } from '../../run.mjs';
import { juliaHost } from '../../julia.mjs';
import { ExitStatus } from '../../kernel.mjs';
import { CODE_INSTALL_IO, codeInstaller } from '../../code-install.mjs';

const here = dirname(fileURLToPath(import.meta.url));
const tree = join(here, '..', '..', '..', '..');
const [path, mode, ...rest] = process.argv.slice(2);
const julia = juliaHost({ fail(error) { throw error; } });
const start = performance.now();
let session;
let install;
let installs = 0;
let refused = 0;
const hostExtra = { ...julia.imports };
hostExtra.io = (...args) => {
  if (args[0] !== CODE_INSTALL_IO) return session.host.imports.io(...args);
  install ??= codeInstaller(() => session.instance.exports, session.is64, {
    reportError: error => console.error(error.message),
    instantiate(module, imports) {
      const exports = session.instance.exports;
      const action = exports.eh_install_action ? exports.eh_install_action() : 0;
      if (action === 1) {
        ++refused;
        throw new Error('the host refused the module');
      }
      if (action === 2) exports.interrupt();
      new WebAssembly.Instance(module, imports);
      ++installs;
    },
  });
  return install(args[1], Number(args[2]), args[3], Number(args[4]), args[5]);
};

const stackKiB = Number(process.env.ENGINE_STACK_KIB ?? 8192);
session = instantiate(readFileSync(path), {
  args: [path, '--compile=min', '-g0', '--', mode, ...rest],
  env: {
    PWD: '/',
    ...(mode === 'eh-stack-deep' ? { JULIA_WASM_COMPILE_ALL: 'Main' } : {}),
    ...(process.env.EH_FAIL_AT ? { EH_FAIL_AT: process.env.EH_FAIL_AT } : {}),
  },
  hostExtra,
  installCode: true, processes: false,
  preopens: [{ host: here, guest: '/eh' }, { host: join(tree, 'base'), guest: '/base' }],
});
const { instance } = session;
instance.exports.engine_stack(session.is64 ? BigInt(stackKiB * 1024) : stackKiB * 1024);
julia.attach(instance, session.module, session.moduleName);
let lastArmed = 0;
const interrupter = setInterval(() => {
  const armed = instance.exports.eh_interrupt_armed();
  if (armed === -1) {
    instance.exports.interrupt();
  } else if (armed !== 0 && armed !== lastArmed) {
    lastArmed = armed;
    instance.exports.interrupt();
  }
}, 2);
try {
  try {
    await WebAssembly.promising(instance.exports._start)();
  } catch (error) {
    if (!(error instanceof ExitStatus && error.code === 0)) throw error;
  }
  if (!mode.startsWith('eh-stack')) assert.ok(installs >= 1, 'no code was installed');
  console.log(JSON.stringify({ mode, installs, refused, elapsed_ms: performance.now() - start }));
} finally {
  clearInterval(interrupter);
  julia.dispose();
  session.kernel.stop();
  await session.sys.drainOutput();
  session.dispose();
}
