// This file is a part of Julia. License is MIT: https://julialang.org/license

import { createHash } from 'node:crypto';
import { mkdirSync, readFileSync, realpathSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { pathToFileURL } from 'node:url';
import { isDeepStrictEqual } from 'node:util';
import { instantiate } from './run.mjs';
import { juliaHost } from './julia.mjs';
import { ExitStatus } from './kernel.mjs';
import {
  decodeRecord, encodeChunk, encodeRecord, limits, readJiHeader, verifyPair,
} from './pkgimage-format.mjs';
import { checkChunkRuntime } from './pkgimage-chunk.mjs';
import { leafProfile, verifiedDependency } from './pkgimage-load.mjs';

export { leafProfile };

export const hash = bytes => createHash('sha256').update(bytes).digest('hex');
export const blob = bytes => ({ length: bytes.length, sha256: hash(bytes) });

function check(ok, message) {
  if (!ok) throw new Error(message);
}

const restore = `
const noise = [zeros(UInt8, 1024) for _ in 1:parse(Int, ARGS[3])]
m = Base.require(Main, Symbol(ARGS[1]))
@assert realpath(Base.pkgorigins[Base.PkgId(m)].cachepath) == ARGS[2]
if length(ARGS) == 6
    id = Base.PkgId(Base.UUID(parse(UInt128, ARGS[4], base=16)), ARGS[5])
    @assert realpath(Base.pkgorigins[id].cachepath) == ARGS[6]
end
`;

async function capture({ exe, code, name, cache, digest, ordinal, flags, noise = 0, coverage = false, dependencyArgs, host }) {
  const args = [exe, '--startup-file=no', '--pkgimages=existing', '--compiled-modules=strict',
    '--compile=no', ...(coverage ? ['--code-coverage=user'] : []),
    ...(coverage === 2 ? ['--code-coverage-mode=count'] : []),
    '-e', restore, '--', name, cache, String(noise), ...dependencyArgs];
  const env = { PWD: process.cwd(), JULIA_PKG_OFFLINE: 'true', JULIA_PKG_SERVER: 'http://127.0.0.1:9' };
  for (const key of ['JULIA_DEPOT_PATH', 'JULIA_LOAD_PATH', 'HOME', 'TMPDIR'])
    if (process.env[key]) env[key] = process.env[key];
  for (const key of ['http_proxy', 'https_proxy', 'all_proxy', 'no_proxy'])
    env[key] = env[key.toUpperCase()] = key === 'no_proxy' ? '127.0.0.1,localhost' : env.JULIA_PKG_SERVER;
  const julia = juliaHost({ fail(error) { throw error; } });
  const session = host.instantiate(code, { args, env, processes: false, installCode: false, hostExtra: julia.imports });
  try {
    const live = session.instance.exports;
    const kib = key => Number(process.execArgv.findLast(a => a.startsWith('--' + key + '='))?.split('=')[1] ?? 984);
    const stack = Math.min(kib('stack-size'), kib('wasm-stack-switching-stack-size')) * 1024;
    live.engine_stack(session.is64 ? BigInt(stack) : stack);
    julia.attach(session.instance, session.module, session.moduleName);
    const p = Number(live.pkgimage_capture(ordinal, flags));
    check(p > 0, 'producer unavailable');
    new Uint8Array(live.memory.buffer, p, 32).set(Buffer.from(digest, 'hex'));
    const table = live.__indirect_function_table;
    const initial = table.length;
    try {
      await WebAssembly.promising(live._start)();
    } catch (e) {
      if (!(e instanceof ExitStatus && e.code === 0)) throw e;
    }
    await session.sys.drainOutput();
    check(table.length === initial, 'producer grew the function table');
    const view = new DataView(live.memory.buffer, p);
    const n = view.getUint32(32, true);
    check(n && n <= 2 * limits.group, 'no bounded capture for the selected cache');
    const ptr = session.is64 ? Number(view.getBigUint64(40, true)) : view.getUint32(40, true);
    const result = JSON.parse(Buffer.from(live.memory.buffer, ptr, n).toString('utf8'));
    check(!result.requests, 'unexpected online compilation');
    return result;
  } finally {
    julia.dispose();
    session.dispose();
  }
}

export function helper(name, signature) {
  const type = c => ({ i: 0x7f, j: 0x7e })[c];
  return { kind: 'function', name, params: [...signature.slice(1)].map(type),
    results: signature[0] === 'v' ? [] : [type(signature[0])] };
}

function encodeRecipe(r, runtime, header) {
  const { ordinal, spec, invoke, returnAbi, invokeApi, witness, slots, step, stepOut } = r;
  const imports = r.imports.map(({ kind, name, signature, type = null }) => {
    if (kind) return { kind, symbol: null, type };
    const exact = helper(name, signature);
    const symbol = runtime.symbols.findIndex(s => isDeepStrictEqual(s, exact));
    return { kind, symbol, type };
  });
  if (imports.some(b => b.symbol === -1)) return null;
  const chunk = { ...header, ...runtime.target, slots, imports, step, stepOut,
    template: Buffer.from(r.template, 'hex'), data: { align: r.align, bytes: Buffer.from(r.data, 'hex') },
    fixups: r.fixups.map(f => ({ ...f, addend: BigInt(f.addend), width: runtime.target.pointerBits })),
    roots: r.roots,
    entries: [{ ordinal, spec, invoke, returnAbi, invokeApi, witness }],
  };
  checkChunkRuntime(chunk, runtime);
  check(WebAssembly.validate(chunk.template), 'engine rejected template');
  return encodeChunk(chunk);
}

export async function emit({ exe, cache, runtimeRecord, requestRecord, ordinal = 0, noise = 0, dependency,
  host = { instantiate, readFileSync, realpathSync } }) {
  const runtime = decodeRecord('runtime', runtimeRecord);
  const request = decodeRecord('request', requestRecord);
  const expectedRuntime = hash(runtimeRecord), expectedRequest = hash(requestRecord);
  const code = host.readFileSync(exe + '.wasm'), ji = host.readFileSync(cache);
  check(runtime.variant === 'jit' && !runtime.split && isDeepStrictEqual(blob(code), runtime.code) &&
    request.runtime === expectedRuntime, 'expected matching monolithic JIT release');
  const { providers, required, preferences, flags } = readJiHeader(ji, runtime);
  const primary = providers[0];
  check(providers.length === 1 && primary.uuid === request.package &&
    request.graph.find(node => node.uuid === request.package).name === primary.name,
  'expected one matching provider');
  check(isDeepStrictEqual(flags, request.profile.ji), 'request does not describe the selected cache');
  check(Number.isInteger(ordinal) && ordinal >= 0 && ordinal <= limits.ordinals, 'invalid CI ordinal');
  const dependencyArgs = [];
  const requirements = required.map(id => {
    if (runtime.systemModules.some(system => isDeepStrictEqual(system, id))) return { id, cache: null };
    check(dependency && !dependencyArgs.length, 'expected a single dependency');
    dependencyArgs.push(id.uuid, id.name, host.realpathSync(dependency.cache));
    return { id, cache: { manifest: hash(dependency.manifestRecord), ji: blob(dependency.ji) } };
  });
  const depDigest = await verifiedDependency({ runtime, request,
    manifest: { runtime: expectedRuntime, required: requirements } }, runtimeRecord, dependency);
  if (depDigest) check(hash(host.readFileSync(dependency.cache)) === depDigest, 'wrong dependency cache');
  const coverage = flags.coverage;
  const selected = isDeepStrictEqual(request.profile, leafProfile) && !preferences.length;
  const digest = hash(ji);
  const result = await capture({ exe, code, name: primary.name, cache: host.realpathSync(cache),
    digest, ordinal, noise, coverage, dependencyArgs, host, flags: selected ? request.profile.codeFlags : -1 });
  if (depDigest) check(hash(host.readFileSync(dependency.cache)) === depDigest, 'changed dependency cache');
  check(result.uuid === primary.uuid && result.buildId === primary.buildId && hash(host.readFileSync(cache)) === digest,
    'changed provider or cache');
  check(result.triple === runtime.triple && hash(result.layout + '\n') === runtime.layout &&
    runtime.cpu === 'generic' && runtime.eh === 'exnref' && runtime.sjlj &&
    runtime.features.includes('exception-handling') && runtime.features.includes('tail-call'),
  'release target mismatch');
  check(!ordinal || (result.records.length === 1 && result.records[0].ordinal === ordinal), 'unknown ordinal');
  const chunks = [], omissions = [];
  let total = 0, slots = 0;
  for (const record of result.records) {
    if (record.reason) {
      omissions.push(record);
      continue;
    }
    check(selected && result.flags === request.profile.codeFlags && !coverage && !result.coverage,
      'unexpected code for unsupported profile');
    const bytes = encodeRecipe(record, runtime, { ordinal: chunks.length, runtime: expectedRuntime,
      request: expectedRequest, ji: digest });
    if (!bytes) {
      omissions.push({ ordinal: record.ordinal, reason: 'UNSUPPORTED' });
      continue;
    }
    if (total + bytes.length > limits.group || slots + record.slots > limits.slots) {
      omissions.push({ ordinal: record.ordinal, reason: 'LIMIT' });
      continue;
    }
    total += bytes.length;
    slots += record.slots;
    chunks.push(bytes);
  }
  const manifest = { runtime: expectedRuntime, request: expectedRequest, target: runtime.target,
    profile: request.profile, providers, required: requirements,
    preferences: hash(preferences), ji: blob(ji), chunks: chunks.map(blob), omissions };
  const manifestRecord = encodeRecord('manifest', manifest);
  const expectedManifest = hash(manifestRecord);
  await verifyPair({ runtimeRecord, requestRecord, manifestRecord, expectedRuntime, expectedRequest,
    expectedManifest, liveProfile: request.profile, ji, chunks });
  return { manifestRecord, chunks, receipt: { expectedRuntime, expectedRequest, expectedManifest,
    provider: primary, ji: manifest.ji, chunks: manifest.chunks, omissions, requested: result.records.length,
    emitted: chunks.length, skipped: omissions.length, requests: result.requests, node: process.version } };
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  const [exe, cache, release, request, out, ordinal = '0'] = process.argv.slice(2);
  check(out, 'usage: pkgimage-emit.mjs EXE CACHE RUNTIME REQUEST OUTPUT [ORDINAL]');
  const { manifestRecord, chunks, receipt } = await emit({ exe: realpathSync(exe), cache,
    runtimeRecord: readFileSync(release), requestRecord: readFileSync(request), ordinal: Number(ordinal) });
  mkdirSync(out);
  chunks.forEach((bytes, i) => writeFileSync(join(out, 'chunk-' + i + '.bin'), bytes));
  writeFileSync(join(out, 'manifest.bin'), manifestRecord);
  writeFileSync(join(out, 'receipt.json'), JSON.stringify(receipt, null, 2) + '\n');
  console.log(JSON.stringify(receipt));
}
