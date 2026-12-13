// This file is a part of Julia. License is MIT: https://julialang.org/license

// The platform-neutral part of a loader: what a module's bytes and imports
// say about it, the imports a module gets from the host for a given set of
// services (`sys`: node.mjs, web.mjs), and the delivery of interrupts. A
// loader compiles and instantiates the module itself, synchronously or not
// as its platform allows. Nothing here uses a platform API.

import { Kernel, Memory } from './kernel.mjs';
import { wasi } from './wasi.mjs';
import { uvHost } from './uv.mjs';
import { CODE_INSTALL_IO, codeInstaller } from './code-install.mjs';

// Whether the memory (defined or imported) of the module whose bytes, or
// the start of them, are `bytes` is a memory64: true or false, or null if
// `bytes` ends before the memory's type and the code section.
export function memoryIs64(bytes) {
  let p = 8;
  const u8 = () => { if (p >= bytes.length) throw new RangeError('short'); return bytes[p++]; };
  const leb = () => { let r = 0, s = 0, b; do { b = u8(); r += (b & 0x7f) * 2 ** s; s += 7; } while (b & 0x80); return r; };
  const name = () => { const n = leb(); p += n; };
  const limits = () => { const f = leb(); leb(); if (f & 1) leb(); return f; };
  try {
    while (p < bytes.length) {
      const id = u8(), size = leb(), end = p + size;
      if (id === 2) {
        for (let n = leb(); n > 0; n--) {
          name(); name();
          const kind = u8();
          if (kind === 0) leb();
          else if (kind === 1) { u8(); limits(); }
          else if (kind === 2) return (limits() & 4) !== 0;
          else if (kind === 3) { u8(); u8(); }
          else if (kind === 4) { u8(); leb(); }
        }
      } else if (id === 5) {
        return leb() > 0 && (limits() & 4) !== 0;
      } else if (id === 10 || id === 11) return false;
      p = end;
    }
    return null;
  } catch (e) {
    if (e instanceof RangeError) return null;
    throw e;
  }
}

export const PREVIEW1 = 'wasi_snapshot_preview1';
const HOST_NAMES = new Set(['wait', 'wake', 'io']);

// The name of the import module through which `module` reaches the host
// (null if it imports none of the host's functions). Throws if more than
// one module does, or if the module is not `expected` (when given).
export function hostModuleName(module, expected = null) {
  const names = new Set();
  for (const i of WebAssembly.Module.imports(module))
    if (i.module !== PREVIEW1 && HOST_NAMES.has(i.name)) names.add(i.module);
  if (names.size > 1) throw new Error(`host functions are imported from several modules: ${[...names].join(', ')}`);
  const name = names.size === 1 ? [...names][0] : null;
  if (expected !== null && name !== null && name !== expected)
    throw new Error(`the module imports the host as "${name}", not "${expected}"`);
  return name;
}

// The module's name for the host path `path` through `preopens`
// ([{host, guest}]), or null.
export function guestPath(preopens, path) {
  for (const { host, guest } of preopens) {
    if (host === '/') return guest === '/' ? path : path === '/' ? guest : guest + path;
    if (path === host) return guest;
    if (path.startsWith(`${host}/`)) return (guest === '/' ? '' : guest) + path.slice(host.length);
  }
  return null;
}

// The imports of `module` (a WebAssembly.Module whose memory is 64-bit if
// `is64`) over the services `sys`. `preopens` ([{host, guest}]) are opened
// in order after the inherited slots. `processes`: whether the module may start
// processes and signal those it did not start. `hostExtra` adds functions
// to the host import module (for example the runtime's task switch);
// `extra` adds other import modules. `trace`, if given, is called with a
// line per call of the host's io and wake. Returns {imports, kernel, host,
// moduleName, attach(instance), dispose()}: attach is called with the
// instance before it runs; dispose releases everything the instance holds
// at the host. If linking fails, what it had opened is released before it
// throws.
export function link(module, { is64, sys, args, env, moduleName = null, hostExtra = {}, extra = {},
  trace = null, installCode = false, packageImage = null,
  preopens = [{ host: '/', guest: '/' }], processes = true, inherited = [] }) {
  const name = hostModuleName(module, moduleName);
  let instance = null;
  const mem = new Memory(is64, () => instance.exports.memory);
  const kernel = new Kernel();
  let uv = null;
  const dispose = () => {
    kernel.closeAll();
    packageImage?.dispose?.();
    uv?.dispose();
    sys.dispose();
  };
  try {
    for (let fd = 0; fd < 3; fd++)
      kernel.set(fd, inherited[fd] ? sys.inherit(kernel, fd, inherited[fd]) : sys.stdio(kernel, fd));
    for (let fd = 3; fd < inherited.length; fd++)
      if (inherited[fd]) kernel.set(fd, sys.inherit(kernel, fd, inherited[fd]));
    const preopenStart = Math.max(3, inherited.length);
    for (const { host: dir, guest } of preopens)
      kernel.preopen(guest, sys.preopen(kernel, dir), preopenStart);
    uv = uvHost({ mem, kernel, sys, is64, processes, env });
    if (installCode && packageImage) {
      const io = uv.imports.io;
      uv.imports.io = (op, ...args) => {
        if (op === 47) return packageImage(mem, ...args);
        if ((op & 0x7fffffff) === 48 && packageImage.io) return packageImage.io(kernel, mem, ...args);
        return io(op, ...args);
      };
    }
    const host = { ...uv.imports };
    if (installCode && WebAssembly.Module.exports(module).some(
      ({ name, kind }) => name === '__indirect_function_table' && kind === 'table')) {
      const install = codeInstaller(() => instance?.exports, is64, { reportError: (error) => trace?.(error.message) });
      const io = host.io;
      host.io = (op, req, reqLen, res, resLen, token) => op === CODE_INSTALL_IO
        ? install(req, Number(reqLen), res, Number(resLen), token)
        : io(op, req, reqLen, res, resLen, token);
    }
    if (trace) traceHost(host, trace);
    const stackPointer = () => instance?.exports.__stack_pointer ?? null;
    const imports = { ...extra, [PREVIEW1]: wasi({ mem, kernel, sys, args, env, stackPointer, preopenStart })(module) };
    if (name !== null) {
      const provided = { ...host, ...hostExtra };
      const missing = WebAssembly.Module.imports(module)
        .filter((i) => i.module === name && !(i.name in provided)).map((i) => i.name);
      if (missing.length > 0) throw new Error(`the host does not provide ${name}.${missing.join(`, ${name}.`)}`);
      imports[name] = provided;
    }
    const attach = (inst) => {
      instance = inst;
      if (installCode && packageImage) instance.exports.pkgimage_enable?.();
      const request = inst.exports.request_signal_exit;
      if (typeof request === 'function') {
        kernel.onSignalExit = (signum) => {
          if (!request(signum)) return false;
          uv.imports.wake();
          return true;
        };
      }
    };
    return { imports, kernel, host: uv, moduleName: name, attach, dispose };
  } catch (e) {
    dispose();
    throw e;
  }
}

function traceHost(host, log) {
  const io = host.io;
  host.io = (op, req, reqLen, res, resCap, token) => {
    const r = io(op, req, reqLen, res, resCap, token);
    log(`io op=${op} token=${BigInt.asUintN(64, token)} -> ${r}`);
    return r;
  };
  const wake = host.wake;
  host.wake = () => { log('wake'); wake(); };
}

// Interrupts: sys.interruptSource's requests, or the terminal's interrupt
// character in raw mode when the module is not reading standard input
// (sys.onInterruptChar; the character is then not input). One is delivered
// (the `interrupt` export is called, then the module woken) while the
// module is suspended in the host, and otherwise at its next wait, of any
// deadline. A second request within `grace` ms calls fail(130). Returns a
// function that stops delivering them.
export function deliverInterrupts({ instance, kernel, sys, host }, fail, grace = INTERRUPT_GRACE) {
  const interrupt = instance.exports.interrupt;
  if (typeof interrupt !== 'function') return () => {};
  let last = -Infinity;
  kernel.onInterrupt = () => {
    try { interrupt(); } catch {}
    host.imports.wake();
  };
  const request = () => {
    const now = sys.now();
    if (now - last < grace) { fail(130); return; }
    last = now;
    kernel.interrupt();
  };
  const source = sys.interruptSource(request);
  // The terminal is read through any descriptor that refers to it (the
  // module may read a duplicate of descriptor 0).
  const terminal = kernel.get(0);
  const readsTerminal = () => {
    for (const fd of kernel.reading.keys()) if (kernel.get(fd) === terminal) return true;
    for (const fd of host.watchedForReading()) if (kernel.get(fd) === terminal) return true;
    return false;
  };
  sys.onInterruptChar = () => {
    if (readsTerminal()) return false;
    request();
    return true;
  };
  kernel.onIdle = (waiting) => (waiting || kernel.yields > 0 ? source.arm() : source.disarm());
  return () => { kernel.onIdle = null; kernel.onInterrupt = null; source.disarm(); sys.onInterruptChar = null; };
}
export const INTERRUPT_GRACE = 1000;
