// This file is a part of Julia. License is MIT: https://julialang.org/license

// Runs the worlds fixture; each code installation calls the guest's install hook after the
// engine compiled the module and before it is instantiated, and the hook must report
// no entry published for the code being installed.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { instantiate } from '../../run.mjs';
import { juliaHost } from '../../julia.mjs';
import { ExitStatus } from '../../kernel.mjs';
import { CODE_INSTALL_IO, codeInstaller } from '../../code-install.mjs';

const [path, mode, ...rest] = process.argv.slice(2);
const julia = juliaHost({ fail(error) { throw error; } });
const start = performance.now();
let session;
let install;
let installs = 0;
const hookResults = [];
const hostExtra = { ...julia.imports };
hostExtra.io = (...args) => {
  if (args[0] !== CODE_INSTALL_IO) return session.host.imports.io(...args);
  install ??= codeInstaller(() => session.instance.exports, session.is64, {
    reportError: error => console.error(error.message),
    instantiate(module, imports) {
      const result = session.instance.exports.worlds_install_hook();
      hookResults.push(result);
      if (result !== 0) throw new Error(`install hook reported ${result}`);
      new WebAssembly.Instance(module, imports);
      ++installs;
    },
  });
  return install(args[1], Number(args[2]), args[3], Number(args[4]), args[5]);
};

const env = { PWD: process.cwd() };
if (mode === 'compile-all') env.JULIA_WASM_COMPILE_ALL = 'Main';
session = instantiate(readFileSync(path), {
  args: [path, '--compile=min', '-g0', '--', mode, ...rest], env, hostExtra,
  installCode: true, processes: false, preopens: [],
});
const { instance } = session;
instance.exports.engine_stack(session.is64 ? 8388608n : 8388608);
julia.attach(instance, session.module, session.moduleName);
try {
  try {
    await WebAssembly.promising(instance.exports._start)();
  } catch (error) {
    if (!(error instanceof ExitStatus && error.code === 0)) throw error;
  }
  if (mode !== 'census') assert.ok(installs >= 1, 'no code was installed');
  assert.ok(hookResults.every(r => r === 0));
  console.log(JSON.stringify({ mode, installs, elapsed_ms: performance.now() - start }));
} finally {
  julia.dispose();
  session.kernel.stop();
  await session.sys.drainOutput();
  session.dispose();
}
