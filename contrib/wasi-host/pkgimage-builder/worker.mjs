// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { readFileSync as read } from 'node:fs';
import { serialize, deserialize } from 'node:v8';
import { link, memoryIs64 } from '../instance.mjs';
import { MemFS } from '../memfs.mjs';
import { webSystem } from '../web.mjs';
import { juliaHost } from '../julia.mjs';
import { ExitStatus } from '../kernel.mjs';
import { emit, hash } from '../pkgimage-emit.mjs';
import { decodeChunk, decodeRecord } from '../pkgimage-format.mjs';
import { packageImage } from '../pkgimage-load.mjs';
import { witness } from '../test/guest-pkgimage-browser/witness.mjs';
import { offline } from './process.mjs';
import { crc32c, dashed } from './sources.mjs';

const input = [];
for await (const chunk of process.stdin) input.push(chunk);
const job = deserialize(Buffer.concat(input));
const { mode, root, runtimeRecord, requestRecord, dependency } = job;
const code = read(process.argv[2]);
if (runtimeRecord) assert.equal(hash(code), decodeRecord('runtime', runtimeRecord).code.sha256);
const is64 = memoryIs64(code);
assert.equal(process.permission.has('child'), false);
assert.equal(process.permission.has('fs.write'), false);
assert.equal(process.permission.has('fs.read', '/etc/passwd'), false);
const module = new WebAssembly.Module(code);
const exe = '/julia/bin/julia';
const depot = mode === 'replay' ? '/moved' : '/depot';
const cache = depot + '/' + job.path;
const env = { ...offline, JULIA_DEPOT_PATH: depot, JULIA_LOAD_PATH: '/project:@stdlib',
  HOME: '/home', TMPDIR: '/tmp', PWD: '/', JULIA_WASI_NO_SPAWN: '1', JULIA_NUM_THREADS: '1' };

let exceeded = false;
function filesystem(ji) {
  const fs = new MemFS();
  fs.mkdirSync('/tmp');
  fs.mkdirSync('/home');
  for (const [file, text] of job.stdlib ?? []) fs.addFile('/julia/share/julia/stdlib/v1.14/' + file, Buffer.from(text));
  fs.addFile(exe, code, 0o755);
  for (const [file, text] of Object.entries(job.project)) fs.addFile('/project/' + file, Buffer.from(text));
  for (const { path, bytes } of job.sources) fs.addFile(depot + '/' + path, bytes);
  if (dependency) fs.addFile(depot + '/' + dependency.path, dependency.ji);
  if (ji) fs.addFile(cache, ji);
  for (const dir of ['/project', '/julia', depot]) fs.protect(dir);
  const setLength = fs.setLength.bind(fs);
  let budget = job.bytes;
  fs.setLength = (node, n) => {
    if ((budget -= Math.max(0, n - node.length)) < 0) {
      exceeded = true;
      throw Error('worker size limit');
    }
    setLength(node, n);
  };
  return fs;
}

let output = '';
function instantiate(fs, { args, hostExtra, packageImage }) {
  const sink = bytes => {
    if (output.length + bytes.length > 65536) throw Error('guest log limit');
    output += Buffer.from(bytes).toString();
  };
  const sys = webSystem({ fs, stdout: sink, stderr: sink });
  delete sys.fetch;
  const session = link(module, { sys, is64, args, env, hostExtra, processes: false,
    installCode: !!packageImage, packageImage });
  sys.endInput();
  const instance = new WebAssembly.Instance(module, session.imports);
  session.attach(instance);
  return { ...session, instance, is64, module, sys };
}

async function run(fs, options, program, args = [], lookup) {
  output = '';
  const julia = juliaHost({ fail(e) { throw e; } });
  const session = instantiate(fs, { hostExtra: julia.imports, packageImage: lookup,
    args: [exe, '--startup-file=no', '--compiled-modules=existing', ...options, '-e', program, '--', ...args] });
  try {
    const x = session.instance.exports;
    x.engine_stack(is64 ? 20971520n : 20971520);
    julia.attach(session.instance, module, session.moduleName);
    try { await WebAssembly.promising(x._start)(); }
    catch (e) { if (!(e instanceof ExitStatus && e.code === 0)) throw e; }
    await session.sys.drainOutput();
  } finally {
    julia.dispose();
    session.dispose();
  }
}

async function produce() {
  const fs = filesystem();
  await run(fs, ['-J', exe, '--pkgimages=no', '-O0', '--output-incremental=yes', '--output-ji=/tmp/cache.ji'],
    read(new URL('./cache.jl', import.meta.url), 'utf8'), [dashed(root.uuid), root.name]);
  const raw = fs.node('/tmp/cache.ji', true, 'read').bytes();
  const ji = Buffer.concat([raw, Buffer.alloc(8)]);
  ji.writeUInt32LE(crc32c(ji.subarray(0, -4)), ji.length - 4);
  if (mode === 'prepare') {
    await run(filesystem(), ['--pkgimages=no', '--compile=no'],
      read(new URL('../test/guest-pkgimage-emit/modules.jl', import.meta.url), 'utf8'));
    return { ji, modules: output };
  }
  const clean = filesystem(ji);
  const host = {
    readFileSync: path => path === exe + '.wasm' ? code : clean.node(path, true, 'read').bytes(),
    realpathSync: path => path,
    instantiate: (_, options) => instantiate(clean, options),
  };
  if (dependency) dependency.cache = depot + '/' + dependency.path;
  output = '';
  return { ji, ...await emit({ host, exe, cache, runtimeRecord, requestRecord, dependency }) };
}

async function replay() {
  const lookup = job.pair.chunks.length ? await packageImage({ runtimeRecord, requestRecord,
    ...job.pair.receipt, ...job.pair, dependency }) : undefined;
  const { symbols, target } = decodeRecord('runtime', runtimeRecord);
  const boxes = job.pair.chunks.map(c => decodeChunk(c).imports.findIndex(b => b.kind === 0 &&
    symbols[b.symbol].name === 'ijl_box_int' + target.pointerBits));
  const check = witness(boxes);
  const program = read(new URL('./replay.jl', import.meta.url), 'utf8');
  await run(filesystem(job.pair.ji), ['--compile=no', '--pkgimages=existing'], program,
    [root.name, cache, dependency ? depot + '/' + dependency.path : '', String(job.delta), String(job.weak)], lookup);
  assert.equal(output.trim(), 'PASS ' + root.name);
  const d = job.delta;
  const traces = root.name === 'WorldPkg' ? [[33], [22, 72], [5, 5 + d, 6 + 2 * d, 7, 7 + d, 8 + 2 * d]] :
    root.name === 'PCLeaf' ? [[333833500, 14]] : [];
  return check(traces);
}

try {
  const result = await (mode === 'replay' ? replay() : produce());
  if (exceeded) throw Error('worker size limit');
  process.stdout.write(serialize(result));
} catch (error) {
  console.error(exceeded ? 'worker size limit' : error, output);
  process.exitCode = 1;
}
