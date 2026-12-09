// This file is a part of Julia. License is MIT: https://julialang.org/license

// Runs the tiering fixture (tier.cpp). The guest reads tier.jl from /tier. The command line
// after the module is: mode, then the mode's arguments; BOOT_COMPILE sets the --compile value
// the guest starts with (min by default: the fixture sets the policy under test itself), and
// JULIA_WASM_TIER_* variables are passed through. While it installs code, the host asks the
// guest what to do (tier_install_action): 0 install, 1 refuse the module, 2 interrupt the
// guest and install.
import { readFileSync } from 'node:fs';
import { dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { instantiate } from '../../run.mjs';
import { juliaHost } from '../../julia.mjs';
import { ExitStatus } from '../../kernel.mjs';
import { CODE_INSTALL_IO, codeInstaller } from '../../code-install.mjs';

const here = dirname(fileURLToPath(import.meta.url));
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
    reportError: error => { if (!process.env.TIER_QUIET) console.error(error.message); },
    instantiate(module, imports) {
      const exports = session.instance.exports;
      const action = exports.tier_install_action ? exports.tier_install_action() : 0;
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

const env = { PWD: '/' };
for (const [k, v] of Object.entries(process.env))
  if (k.startsWith('JULIA_WASM_TIER_') || k === 'JULIA_WASM_COMPILE_ALL') env[k] = v;
const boot = process.env.BOOT_COMPILE ?? 'min';
session = instantiate(readFileSync(path), {
  args: [path, `--compile=${boot}`, '-g0', '--', mode, ...rest], env, hostExtra,
  installCode: true, processes: false, preopens: [{ host: here, guest: '/tier' }],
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
  console.log(JSON.stringify({ mode, args: rest, boot, installs, refused, elapsed_ms: performance.now() - start }));
} finally {
  julia.dispose();
  session.kernel.stop();
  await session.sys.drainOutput();
  session.dispose();
}
