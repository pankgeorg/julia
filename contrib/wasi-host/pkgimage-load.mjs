// This file is a part of Julia. License is MIT: https://julialang.org/license

import { readJiHeader, verifyDependency, verifyPair, verifyPairSync } from './pkgimage-format.mjs';
import { Writer, hex, requireImage, unhex, utf8 } from './pkgimage-wire.mjs';

export const leafProfile = {
  ji: { cacheFlags: 34, coverage: 0, syntax: 0 }, codeFlags: 162,
  codegen: ['debug-info-0', 'no-instrumentation', 'prefer-specsig', 'runtime-O2'],
  preferenceProfile: 'default', syntaxEdition: { major: 1, minor: 13 },
};

function symbolBytes({ name, kind, results, params }) {
  const letter = t => t === 0x7f ? 'i' : t === 0x7e ? 'j' : null;
  let sig = '';
  if (kind === 'function' && results.length <= 1 && results.every(letter) && params.every(letter))
    sig = (results.length ? letter(results[0]) : 'v') + params.map(letter).join('');
  return utf8(name + '\0' + sig + '\0');
}

// io(47) transfers only the verified fields needed by jl_wasm_pkg_install.
// The lookup key comes from the actual buffer restored by Julia.
function project(runtime, m, chunks) {
  const symbols = runtime.symbols.map(symbolBytes);
  const bytes = 136 + symbols.reduce((n, s) => n + s.length, 0) +
    chunks.reduce((n, c) => n + 36 + c.length, 0);
  const w = new Writer(bytes);
  w.u8(1);
  w.u8(runtime.target.pointerBits);
  w.u8(m.profile.codeFlags);
  w.u8(Number(runtime.sjlj));
  w.u16(symbols.length);
  w.u16(chunks.length);
  for (const digest of [m.runtime, m.request, runtime.identityAbi]) w.raw(unhex(digest, 32));
  for (const id of [m.providers[0].uuid, m.providers[0].buildId]) {
    w.raw(unhex(id.slice(0, 16), 8).reverse());
    w.raw(unhex(id.slice(16), 8).reverse());
  }
  for (const s of symbols) w.raw(s);
  for (const [i, chunk] of chunks.entries()) {
    w.u32(m.chunks[i].length);
    w.raw(unhex(m.chunks[i].sha256, 32));
    w.raw(chunk);
  }
  return w.finish();
}

// The caller authenticates the running module and pins R, K and the manifest.
// All input views must be immutable through verification.
export async function packageImage(input) {
  const pair = await verifyPair({ ...input, liveProfile: leafProfile });
  const dependency = await verifiedDependency(pair, input.runtimeRecord, input.dependency);
  return lookupFor(input, pair, dependency);
}

export function packageImageSync(input, hash) {
  return lookupFor(input, verifyPairSync({ ...input, liveProfile: leafProfile }, hash));
}

export async function verifiedDependency(parent, runtimeRecord, dependency) {
  const { manifest, request, runtime } = parent;
  const index = manifest.required.findIndex(dep => dep.cache !== null);
  if (index < 0 && !dependency) return null;
  requireImage(dependency && index >= 0 && manifest.required.filter(dep => dep.cache).length === 1,
    'DEPENDENCY', 'expected one verified dependency');
  const dep = manifest.required[index];
  const root = request.graph.find(node => node.uuid === request.package);
  requireImage(root.deps.length === 1 && root.deps[0] === dep.id.uuid,
    'DEPENDENCY', 'expected a direct dependency');
  const { manifestRecord, requestRecord, ji, chunks } = dependency;
  const child = await verifyDependency(parent, index, manifestRecord, requestRecord);
  const pair = await verifyPair({ runtimeRecord, manifestRecord, requestRecord, ji, chunks,
    expectedRuntime: manifest.runtime, expectedRequest: child.request,
    expectedManifest: dep.cache.manifest, liveProfile: leafProfile });
  requireImage(child.providers.length === 1 && pair.request.graph.length === 1 &&
    child.required.every(req => req.cache === null) && !readJiHeader(ji, runtime).preferences.length,
    'DEPENDENCY', 'unsupported dependency closure');
  return child.ji.sha256;
}

function lookupFor(input, { runtime, request, manifest }, dependency = null) {
  requireImage(runtime.variant === 'jit' && manifest.providers.length === 1 &&
    (dependency || (request.graph.length === 1 && manifest.required.every(dep => dep.cache === null))),
    'DEPENDENCY', 'expected a verified closure');
  requireImage(!readJiHeader(input.ji, runtime).preferences.length, 'FLAGS', 'unsupported preference inputs');
  requireImage(input.chunks.length > 0, 'LENGTH', 'no saved code');
  const bytes = project(runtime, manifest, input.chunks);
  const restored = new WeakSet();
  return function lookup(mem, key, keySize, dest, capacity, token) {
    if (token !== 0n || Number(keySize) !== 32) return 0;
    const digest = hex(mem.bytes(key, 32));
    if (digest === dependency && Number(capacity) === 0) restored.add(mem);
    if (digest !== manifest.ji.sha256 || (dependency && !restored.has(mem))) return 0;
    if (Number(capacity) === 0) return bytes.length;
    if (Number(capacity) !== bytes.length) return 0;
    mem.bytes(dest, bytes.length).set(bytes);
    return bytes.length;
  };
}
