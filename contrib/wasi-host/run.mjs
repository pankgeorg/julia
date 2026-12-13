// This file is a part of Julia. License is MIT: https://julialang.org/license

// Runs a WASI preview1 module (wasm32 or wasm64) under Node with JSPI:
//
//   node run.mjs [options] module.wasm [args...]
//
//   --dir=HOST[::GUEST]  preopen host directory HOST as GUEST (default: the
//                        same name); repeatable.
//   --allow-processes    let the module start host processes and signal
//                        processes it did not start
//   --host-env           give ordinary runs the host's environment
//   --env=NAME[=VALUE]   give the module NAME, with VALUE or the host's
//                        value; repeatable
//   --argv0=NAME         the module's argv[0] (default: module.wasm)
//   --self-spawn         start only the invoking command (another instance of
//                        the same module); other files fail with ENOSYS
//   --module-name=NAME   check the name of the module's host import module
//   --reproducible-image use logical clocks, reproducible entropy and empty stdin
//   --image-dir=HOST::GUEST  set the producer's preopens; the first reserves
//                        its guest subtree for these mounts
//   --signal-exit-grace-ms=N  allow N milliseconds for fatal signal cleanup and output
//   --image-sources=FILE hash the newline-separated guest paths listed in FILE
//   --pkgimage=SHA256:CACHE.ji  pin the local package image receipt for this cache
//   --pkgimage-service=FILE  trusted loopback package image configuration (unrestricted host)
//   --trace              log each call of that module to standard error
//
// With no explicit preopens the module is trusted: it sees the
// whole host file system as "/", the host's environment, and may start and
// signal processes, as the user running the host. With explicit preopens it
// sees only those directories; it may not start processes or signal any but
// its own children, and gets no host environment, unless --allow-processes
// and --host-env say otherwise. A child runs natively with the authority of
// the user running the host: its file, arguments and environment are not
// confined. Either way PWD is the host's working directory as the module
// names it (unset if no preopen contains it), and a child gets the module's
// environment and working directory unless the module gives others. Its
// libuv imports come from the one import module, other than WASI's, that
// imports wait, wake or io.
//
// A child whose file is the module's argv[0] is another instance of the
// same module under this host, with the same options. Its native process
// starts with the host's own environment, never the module's: the module's
// argument bytes, environment bytes and the map of the descriptors it is given (slot, kind,
// direction, a file's position and append flags, bytes the parent's host
// had read ahead) travel on a private stream the child reads whole before
// it instantiates. Its descriptors 0 and up are the slots given; preopens
// follow them. A descriptor an instance was started with and does not give
// its own child is not open in that child.
//
// Signals: a signal the module sends itself is handled in the module (see
// uv.mjs and kernel.mjs); when its default action ends the module, the exit
// status is 128 + the signal, and a child instance also says so on its
// private stream, so that the parent instance sees the child ended by that
// signal. A signal to an instance this one descends from (its getppid(),
// and further up) travels up the private streams and is handled in that
// instance as one from outside; no process is signalled. A signal to a
// child instance waits until the child's host has its listeners in place.
// SIGUSR1 never starts Node's inspector while this loader runs: a listener
// for it is installed when the loader starts, before the module is
// compiled. SIGUSR1 from outside then has the module's disposition (by
// default the run ends with status 138); one that arrives before the module
// runs ends the run as its default action would, and one after the module
// ended is ignored. instantiate() leaves the process's own SIGUSR1 action
// alone outside the instance's lifetime: an embedder that wants no
// inspector passes --disable-sigusr1 to Node.
//
// Interrupts: SIGINT, or the terminal's interrupt character in raw mode
// when the module is not reading standard input (the character is then
// not input), is an interrupt. It is delivered (the `interrupt` export is
// called, then the module woken) while the module is suspended in the host,
// and otherwise at its next wait, of any deadline; a preview1 read or poll
// that is waiting, or starts with one pending, ends with EINTR. A second
// interrupt within INTERRUPT_GRACE ms ends the run at once with status 130.
// The host's JavaScript cannot run while the module computes: a SIGINT
// then waits for the module's next wait if the module has ever yielded
// (waited with deadline 0), and otherwise has its default action
// (termination), so that a module that never waits can still be stopped.
//
// Exit status: the module's, 130 as above, or 1 when the host detects a
// failure (a trap, or a wait that nothing can end). When the module ends,
// the host closes everything it had open and kills the children it did not
// start detached, then ends when Node has nothing left to do (or after
// EXIT_GRACE ms, saying what was left).

import { readFileSync, readSync, writeSync, closeSync, realpathSync } from 'node:fs';
import { posix } from 'node:path';
import { pathToFileURL } from 'node:url';
import process from 'node:process';

import { ExitStatus, SIG, SIGNAL_EXIT_GRACE, byteString, byteText, stringBytes, environmentBytes } from './kernel.mjs';
import { nodeSystem } from './node.mjs';
import { juliaHost, isStackExhaustion } from './julia.mjs';
import { memoryIs64 as memoryType, link, guestPath, deliverInterrupts } from './instance.mjs';
import { IMAGE_MANIFEST_SUFFIX, hasImagePrefix, imageMarker, SplitImageSections } from './image-data.mjs';
import { nodeImageData } from './image-data-node.mjs';
import { imageInputKey, seedInputs } from './seed-inputs.mjs';

export { hostModuleName, guestPath, deliverInterrupts, INTERRUPT_GRACE } from './instance.mjs';

// Whether the module's memory (defined or imported) is a memory64.
export const memoryIs64 = (bytes) => memoryType(bytes) === true;

// Instantiates `bytes` with the Node services and returns {instance,
// module, kernel, sys, is64, moduleName, host, dispose}. `preopens`
// ([{host, guest}]) are opened after the inherited slots. `processes`:
// whether the module may start processes and signal those it did not
// start. `hostExtra` adds functions to the host import module (for example
// the runtime's task switch); `extra` adds other import modules. `trace`:
// whether host calls are logged to standard error. `held`: host descriptors
// above 2 the host keeps for itself, which no child is given. dispose() releases
// everything the instance holds at the host (see the header for children);
// if instantiation fails, what it had opened is released before it throws.
export function instantiate(bytes, { args, env, moduleName = null, hostExtra = {}, extra = {}, trace = false,
  preopens = [{ host: '/', guest: '/' }], processes = true, installCode = true, inherited = [], self = null,
  held = [], imageKey = null, imageData = null, packageImage = null }) {
  const is64 = memoryIs64(bytes);
  const module = new WebAssembly.Module(bytes);
  const marker = imageMarker(module);
  if (marker !== null) {
    new SplitImageSections().scan(bytes);
    if (!hasImagePrefix(bytes)) throw new Error('split image marker must be the first Wasm section');
    if (!imageData) throw new Error(`split image requires its ${IMAGE_MANIFEST_SUFFIX} manifest`);
    imageData.checkCode(bytes, marker);
  } else if (imageData) {
    throw new Error('image manifest does not match the code module');
  }
  const sys = nodeSystem({ self, held, emptyStdin: imageKey !== null });
  if (imageKey !== null) Object.assign(sys, seedInputs(imageKey, env.SOURCE_DATE_EPOCH));
  const log = trace ? (line) => process.stderr.write(`[host] ${line}\n`) : null;
  const linked = link(module, { args, env, moduleName, hostExtra, extra, preopens, processes, installCode,
    inherited, is64, sys, packageImage, trace: log });
  let instance;
  try {
    instance = new WebAssembly.Instance(module, linked.imports);
    imageData?.initialize(instance);
  } catch (e) {
    linked.dispose();
    throw e;
  }
  linked.attach(instance);
  const { kernel, host, dispose } = linked;
  return { instance, module, kernel, sys, is64, moduleName: linked.moduleName, host, dispose };
}

const USAGE = 'usage: run.mjs [--dir=HOST[::GUEST]]... [--allow-processes] [--host-env] [--env=NAME[=VALUE]]...\n'
  + '              [--argv0=NAME] [--self-spawn] [--module-name=NAME] [--trace]\n'
  + '              [--image-dir=HOST::GUEST]... [--no-verify-image]\n'
  + '              [--reproducible-image [--image-sources=FILE]] [--] module.wasm [args...]\n';

// What a parent instance sends a child instance on descriptor `fd` before
// ending it: {fds, args, env, ancestors}, the descriptor map, the module's
// environment and the process ids of the instances' hosts above this one,
// nearest last. Read whole before the module is instantiated. The
// descriptor stays open for the child's lines (controlLine) until the
// process exits.
function readControl(fd) {
  const chunks = [];
  const buf = Buffer.alloc(65536);
  const pause = new Int32Array(new SharedArrayBuffer(4));
  try {
    for (;;) {
      let n;
      try { n = readSync(fd, buf); } catch (e) {
        if (e.code !== 'EAGAIN') throw e;
        Atomics.wait(pause, 0, 0, 1);
        continue;
      }
      if (n === 0) break;
      chunks.push(Buffer.from(buf.subarray(0, n)));
    }
  } catch (e) {
    closeSync(fd);
    throw e;
  }
  return JSON.parse(Buffer.concat(chunks).toString('utf8'));
}

// Writes a line to the parent instance on the control descriptor: "ready"
// (this host's signal listeners are in place), "kill PID N" (signal N to
// the ancestor instance whose host is PID) or "signal N" (the default
// action of signal N ended this instance). Returns whether it was written.
function controlLine(fd, line) {
  const bytes = Buffer.from(`${line}\n`);
  const pause = new Int32Array(new SharedArrayBuffer(4));
  let off = 0;
  try {
    while (off < bytes.length) {
      try { off += writeSync(fd, bytes, off); } catch (e) {
        if (e.code !== 'EAGAIN') throw e;
        Atomics.wait(pause, 0, 0, 1);
      }
    }
    return true;
  } catch { return false; }
}

// Set when the host forces termination: exit without waiting.
let quit = false;

// While no instance exists, SIGUSR1 is only recorded; an instance's host
// has its own listener (uv.mjs).
let usr1Early = false;
let instantiated = false;
const usr1Guard = () => { if (!instantiated) usr1Early = true; };

// The text whose UTF-8 encoding is the byte string `s`, or null.
function guestText(s) {
  if (s === null) return null;
  const text = new TextDecoder('utf-8', { ignoreBOM: true }).decode(stringBytes(s));
  return byteText(text) === s ? text : null;
}

async function main(argv) {
  let moduleName = null;
  let packageOption = null, serviceFile = null;
  let trace = false;
  let argv0 = null;
  let inherited = [];
  let control = null;
  let controlFd = null;
  let selfOnly = false;
  let reproducibleSeed = false;
  let verifyImage = true;
  let imageSources;
  let signalExitGrace = SIGNAL_EXIT_GRACE;
  let allowProcesses = false, hostEnv = false;
  const callerPreopens = [];
  const imagePreopens = [];
  const vars = [];
  while (argv.length > 0 && argv[0].startsWith('--')) {
    const a = argv.shift();
    if (a === '--') break;
    if (a.startsWith('--pkgimage=')) packageOption = a.slice('--pkgimage='.length);
    else if (a.startsWith('--pkgimage-service=')) serviceFile = a.slice('--pkgimage-service='.length);
    else if (a === '--allow-processes') allowProcesses = true;
    else if (a === '--host-env') hostEnv = true;
    else if (a.startsWith('--env=')) vars.push(a.slice('--env='.length));
    else if (a.startsWith('--module-name=')) moduleName = a.slice('--module-name='.length);
    else if (a.startsWith('--argv0=')) argv0 = a.slice('--argv0='.length);
    else if (a === '--self-spawn') selfOnly = true;
    else if (a === '--no-verify-image') verifyImage = false;
    else if (a === '--reproducible-image') reproducibleSeed = true;
    else if (a.startsWith('--image-sources=')) imageSources = a.slice('--image-sources='.length);
    else if (a.startsWith('--signal-exit-grace-ms=')) {
      const ms = a.slice('--signal-exit-grace-ms='.length);
      signalExitGrace = Number(ms);
      if (!/^\d+$/.test(ms) || signalExitGrace > 0x7fffffff) {
        process.stderr.write('host: invalid signal exit grace period\n');
        return 2;
      }
    }
    else if (a.startsWith('--inherit=')) {
      try {
        controlFd = Number(a.slice('--inherit='.length));
        control = readControl(controlFd);
        inherited = control.fds;
        if (!Array.isArray(inherited) || !inherited.every((d) =>
          d === null || (Number.isInteger(d?.kind) && Number.isInteger(d.filetype) &&
            typeof d.read === 'boolean' && typeof d.write === 'boolean'))) throw new Error();
        if (![control.args, control.env].every((list) => Array.isArray(list) &&
          list.every((s) => typeof s === 'string' && !/[^\x01-\xff]/.test(s)))) throw new Error();
        if (!Array.isArray(control.ancestors) || !control.ancestors.every((p) => Number.isInteger(p) && p > 0)) throw new Error();
      } catch {
        process.stderr.write('host: invalid inherited descriptors\n');
        return 2;
      }
      // The SIGUSR1 listener is in place: the parent may signal this
      // process from now on.
      controlLine(controlFd, 'ready');
    }
    else if (a.startsWith('--dir=') || a.startsWith('--image-dir=')) {
      const imageDir = a.startsWith('--image-dir=');
      const [dir, guest = imageDir ? '' : dir] = a.slice(a.indexOf('=') + 1).split('::');
      if (!guest.startsWith('/')) {
        process.stderr.write(`host: a preopen must be named by an absolute guest path: ${a}\n`);
        return 2;
      }
      let host;
      try { host = realpathSync.native(dir, { encoding: 'buffer' }); }
      catch (e) { process.stderr.write(`host: ${dir}: ${e.message}\n`); return 2; }
      const text = host.toString();
      const childPath = host.equals(Buffer.from(text)) ? text :
        dir.startsWith('/') ? dir : `${process.cwd()}/${dir}`;
      if (imageDir) imagePreopens.push({ host, guest: posix.resolve(guest), childPath, option: a });
      else callerPreopens.push({ host, guest, childPath, option: a });
    } else if (a === '--trace') trace = true;
    else { process.stderr.write(`host: unknown option ${a}\n`); return 2; }
  }
  const file = argv[0];
  if (!file) { process.stderr.write(USAGE); return 2; }
  const managedImage = imagePreopens.length > 0;
  if (managedImage) {
    if (control !== null) {
      process.stderr.write('host: --image-dir cannot be used with inherited descriptors\n');
      return 2;
    }
    const root = imagePreopens[0].guest;
    const inImage = (guest) => root === '/' || guest === root || guest.startsWith(root + '/');
    const seen = new Set([root]);
    for (const { guest, option } of imagePreopens.slice(1)) {
      if (!inImage(guest) || seen.has(guest)) {
        process.stderr.write(`host: invalid producer preopen under ${root}: ${option}\n`);
        return 2;
      }
      seen.add(guest);
    }
    for (const { guest, option } of callerPreopens) {
      if (inImage(posix.resolve(guest))) {
        process.stderr.write(`host: ${option} conflicts with the reserved image root ${root}\n`);
        return 2;
      }
    }
  }
  // The image preopens define the producer's entire guest filesystem.
  const preopens = managedImage ? imagePreopens : callerPreopens;
  const trusted = preopens.length === 0;
  if (trusted) preopens.push({ host: Buffer.from('/'), guest: '/' });
  const env = trusted || (hostEnv && !managedImage) ? { ...process.env } : {};
  for (const v of vars) {
    const i = v.indexOf('=');
    if (i > 0) env[v.slice(0, i)] = v.slice(i + 1);
    else if (process.env[v] !== undefined) env[v] = process.env[v];
  }
  delete env.PWD;
  const mapped = preopens.map(({ host, guest }) => ({
    host: byteString(host), guest: byteText(guest),
  }));
  const pwd = guestPath(mapped, byteString(realpathSync.native('.', { encoding: 'buffer' })));
  let guestEnv = control === null ? null : control.env.filter((s) => !s.startsWith('PWD='));
  if (pwd !== null) {
    const text = guestText(pwd);
    if (guestEnv === null && text !== null) env.PWD = text;
    else (guestEnv ??= environmentBytes(env)).push(`PWD=${pwd}`);
  }
  let done, cancelDrain;
  const finished = new Promise((resolve) => { done = resolve; });
  const forced = new Promise((resolve) => { cancelDrain = resolve; });
  let inst;
  let signal = 0;
  // The run ends: nothing the module waits for resumes it any more, while
  // what it wrote can still drain.
  const finish = (code, signum = 0) => {
    if (inst?.kernel.stopped) return;
    signal = signum;
    julia.dispose();
    inst?.kernel.stop();
    done(code);
  };
  const terminate = (signum, force) => {
    finish(128 + signum, signum);
    if (force) {
      quit = true;
      signal = signum;
      cancelDrain();
    }
  };
  const failed = (error) => {
    if (error instanceof ExitStatus)
      return error.signal ? terminate(error.signal, error.force) : finish(error.code);
    if (isStackExhaustion(error))
      process.stderr.write(`host: the engine's stack was exhausted (${error.message}), which the runtime cannot recover from; exiting\n`);
    else
      process.stderr.write(`host: ${error?.stack ?? error}\n`);
    finish(1);
  };
  const julia = juliaHost({ fail: failed });
  try {
    const moduleFile = realpathSync(file);
    const command = argv0 ?? (reproducibleSeed ? guestText(guestPath(mapped, byteString(realpathSync.native(file, { encoding: 'buffer' })))) : file);
    if (command === null) throw new Error('--reproducible-image requires --argv0 for a module outside the preopens or not named in UTF-8');
    const childOptions = [`--argv0=${command}`];
    if (signalExitGrace !== SIGNAL_EXIT_GRACE) childOptions.push(`--signal-exit-grace-ms=${signalExitGrace}`);
    if (!trusted) for (const { childPath, guest } of preopens) childOptions.push(`--dir=${childPath}::${guest}`);
    if (allowProcesses) childOptions.push('--allow-processes');
    if (selfOnly) childOptions.push('--self-spawn');
    if (moduleName !== null) childOptions.push(`--module-name=${moduleName}`);
    if (!verifyImage && !reproducibleSeed) childOptions.push('--no-verify-image');
    if (trace) childOptions.push('--trace');
    const self = {
      command, only: selfOnly,
      ancestors: control?.ancestors ?? [],
      signalAncestor: (pid, signum) => controlFd !== null && controlLine(controlFd, `kill ${pid} ${signum}`),
      arguments: (fd, args) => [...process.execArgv, realpathSync(process.argv[1]), ...childOptions,
        `--inherit=${fd}`, '--', moduleFile, ...args],
    };
    const imageData = nodeImageData(moduleFile, verifyImage || reproducibleSeed);
    const bytes = readFileSync(moduleFile);
    const args = [command, ...(control === null ? argv.slice(1) : control.args.map(stringBytes))];
    const imageKey = reproducibleSeed ? await imageInputKey(bytes, args, guestEnv ?? env, imageSources, mapped) : null;
    let packageImage = null;
    if (packageOption && !imageData && !reproducibleSeed) {
      // Only a restore allowed by Julia's parsed options issues io(47).
      const { localPackageImages, localPackageLookup } = await import('./pkgimage-node.mjs');
      packageImage = localPackageLookup(localPackageImages(bytes), packageOption, error => {
        if (trace) process.stderr.write(`[host] package image skipped: ${error.message}\n`);
      });
    }
    if (serviceFile && trusted && !packageOption && !imageData && !reproducibleSeed) {
      const report = error => {
        if (trace) process.stderr.write(`[host] package image skipped: ${error.message}\n`);
      };
      try {
        const { nodeDemand } = await import('./pkgimage-fetch-node.mjs');
        packageImage = nodeDemand(JSON.parse(readFileSync(serviceFile, 'utf8')), bytes, { report });
      } catch (error) {
        report(error);
      }
    }
    instantiated = true;
    inst = instantiate(bytes, {
      args, env: guestEnv ?? env, moduleName, trace, preopens, inherited, self,
      processes: trusted || allowProcesses, hostExtra: julia.imports,
      held: controlFd === null ? [] : [controlFd],
      imageKey, imageData, packageImage,
    });
    inst.kernel.signalExitGrace = signalExitGrace;
    inst.kernel.onTerminate = terminate;
  } catch (e) {
    process.stderr.write(`host: ${e.message}\n`);
    return 1;
  }
  const { instance, sys } = inst;
  // A hint of the engine's stack size per execution (src/wasm-host.h): V8's
  // main stack is --stack-size and each JSPI stack
  // --wasm-stack-switching-stack-size, both in KiB, 984 unless given as
  // --flag=value to node itself.
  if (typeof instance.exports.engine_stack === 'function') {
    const kib = (flag) => {
      const a = process.execArgv.findLast((x) => x.startsWith(`--${flag}=`));
      return a === undefined ? 984 : Number(a.slice(flag.length + 3));
    };
    const bytes = Math.min(kib('stack-size'), kib('wasm-stack-switching-stack-size')) * 1024;
    instance.exports.engine_stack(inst.is64 ? BigInt(bytes) : bytes);
  }
  if (typeof instance.exports._start !== 'function') {
    process.stderr.write('host: the module exports no _start function\n');
    inst.dispose();
    return 1;
  }
  try {
    julia.attach(instance, inst.module, inst.moduleName);
  } catch (e) {
    process.stderr.write(`host: ${e.message}\n`);
    inst.dispose();
    return 1;
  }

  if (usr1Early) {
    inst.dispose();
    if (controlFd !== null) controlLine(controlFd, `signal ${SIG.USR1}`);
    return 128 + SIG.USR1;
  }

  // A second interrupt stops the module at once: nothing it waits for
  // resumes it, and its output is not waited for.
  const stopInterrupts = deliverInterrupts(inst, (code) => {
    process.stderr.write('host: interrupted\n');
    quit = true;
    stopInterrupts?.();
    julia.dispose();
    inst.dispose();
    done(code);
  });
  const start = WebAssembly.promising(instance.exports._start);
  start().then(() => finish(0), failed);
  // The host's event loop emptied while the module still waits: nothing
  // can end that wait.
  const deadlock = () => { process.stderr.write('host: deadlock, the module waits for an event that cannot come\n'); finish(1); };
  process.once('beforeExit', deadlock);
  const code = await finished;
  process.off('beforeExit', deadlock);
  stopInterrupts();
  if (!quit) await Promise.race([sys.drainOutput(), forced]);
  inst.dispose();
  if (signal && controlFd !== null) controlLine(controlFd, `signal ${signal}`);
  return signal ? 128 + signal : code;
}

const EXIT_GRACE = 1000;

if (process.argv[1] && pathToFileURL(realpathSync(process.argv[1])).href === import.meta.url) {
  process.on('SIGUSR1', usr1Guard);
  process.exitCode = await main(process.argv.slice(2));
  if (quit) process.exit();
  setTimeout(() => {
    const left = process.getActiveResourcesInfo().filter((r) => r !== 'Timeout');
    if (left.length > 0) process.stderr.write(`host: left at exit: ${left.join(', ')}\n`);
    process.exit();
  }, EXIT_GRACE).unref();
}
