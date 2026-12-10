// This file is a part of Julia. License is MIT: https://julialang.org/license

// Runs the foreign-call fixture (ffi.cpp): the guest reads ffi.jl from /ffi and installs
// the code it compiles at run time through the host.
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
const hostExtra = { ...julia.imports };
hostExtra.io = (...args) => {
  if (args[0] !== CODE_INSTALL_IO) return session.host.imports.io(...args);
  install ??= codeInstaller(() => session.instance.exports, session.is64, {
    reportError: error => console.error(error.message),
    instantiate(module, imports) {
      new WebAssembly.Instance(module, imports);
      ++installs;
    },
  });
  return install(args[1], Number(args[2]), args[3], Number(args[4]), args[5]);
};

const stackKiB = Number(process.env.ENGINE_STACK_KIB ?? 8192);
session = instantiate(readFileSync(path), {
  args: [path, '--compile=min', '-g0', '--', mode, ...rest],
  env: { PWD: '/' },
  hostExtra,
  installCode: true, processes: false,
  preopens: [{ host: here, guest: '/ffi' }],
});
const { instance } = session;
instance.exports.engine_stack(session.is64 ? BigInt(stackKiB * 1024) : stackKiB * 1024);
julia.attach(instance, session.module, session.moduleName);
try {
  try {
    await WebAssembly.promising(instance.exports._start)();
  } catch (error) {
    if (!(error instanceof ExitStatus && error.code === 0)) throw error;
  }
  console.log(JSON.stringify({ mode, installs, elapsed_ms: performance.now() - start }));
} finally {
  julia.dispose();
  session.kernel.stop();
  await session.sys.drainOutput();
  session.dispose();
}
