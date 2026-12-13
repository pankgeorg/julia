// This file is a part of Julia. License is MIT: https://julialang.org/license

import { hasImagePrefix, IMAGE_PREFIX_SIZE } from './image-data.mjs';
import { decodeChunk, checkChunkRuntime, omissionReasons, validateSignature } from './pkgimage-chunk.mjs';
import {
  Reader, Writer, alignment, bytesOf, fixedHex, hex, limits, oneOf, requireImage,
  sha256, string, uint, utf8,
} from './pkgimage-wire.mjs';

export { PackageImageError, limits, sha256 } from './pkgimage-wire.mjs';
export { decodeChunk, encodeChunk, prepareChunk } from './pkgimage-chunk.mjs';

const recordMagic = utf8('JLPIMETA');
const recordKinds = Object.freeze({ runtime: 1, request: 2, manifest: 3 });
const tags = Object.freeze({ nil: 0, no: 1, yes: 2, uint: 3, text: 4, list: 5, map: 6 });
const jiMagic = Uint8Array.of(0xfb, 0x6a, 0x6c, 0x69, 13, 10, 26, 10);
const zeroUuid = '0'.repeat(32);
const identityAbiV1 = '25dce955cda10a1887a1403eefafa7eccde283337752fceb6466e9805a963daa';

function fields(object, ...keys) {
  requireImage(object !== null && typeof object === 'object' && !Array.isArray(object) &&
    Object.keys(object).length === keys.length && keys.every(key => Object.hasOwn(object, key)),
  'SCHEMA', 'missing or unknown record field');
}

function list(value, cap = limits.list, min = 0) {
  requireImage(Array.isArray(value), 'SCHEMA', 'expected array');
  requireImage(value.length >= min && value.length <= cap, 'LIMIT', 'array length out of range');
  return value;
}

function text(value, min = 1, max = 256) {
  const size = utf8(value).length;
  requireImage(size >= min && size <= max, 'LIMIT', 'string length out of range');
}

function token(value) {
  text(value, 1, 128);
  requireImage(!/[^a-zA-Z0-9._+\-]/.test(value), 'SCHEMA', 'invalid identifier');
}

function name(value) {
  text(value);
  requireImage(value !== '.' && value !== '..' && !/[/\\:\x00-\x20\x7f]/.test(value),
    'SCHEMA', 'invalid module or file name');
}

function bool(value) {
  requireImage(typeof value === 'boolean', 'SCHEMA', 'expected boolean');
}

function digest(value) { fixedHex(value, 32); }
function uuid(value) { fixedHex(value, 16); }
function build(value) { fixedHex(value, 16); }

function eachOrdered(values, validate, key, cap) {
  let prev;
  for (const value of list(values, cap)) {
    validate(value);
    const next = key(value);
    requireImage(prev === undefined || prev < next, 'ORDER', 'unordered or duplicate set member');
    prev = next;
  }
}

function tokens(values) {
  eachOrdered(values, token, value => value);
}

function bytesRef(value, cap, min = 1) {
  fields(value, 'length', 'sha256');
  uint(value.length, cap, min);
  digest(value.sha256);
}

function width(value) {
  requireImage(value === 32 || value === 64, 'WIDTH', 'unsupported target width');
}

function target(value) {
  fields(value, 'pointerBits', 'tableBits');
  width(value.pointerBits);
  width(value.tableBits);
  requireImage(value.pointerBits === value.tableBits, 'WIDTH', 'v1 requires equal pointer and table widths');
}

function moduleId(value) {
  fields(value, 'uuid', 'name', 'buildId');
  uuid(value.uuid);
  name(value.name);
  build(value.buildId);
}

function moduleKey(id) { return id.uuid + id.name; }

function runtime(value) {
  fields(value, 'variant', 'code', 'imageData', 'split', 'systemModules', 'julia', 'target',
    'triple', 'cpu', 'features', 'eh', 'sjlj', 'layout', 'frameAbi', 'identityAbi',
    'jiAbi', 'symbols', 'libraries', 'installerVersion', 'formatVersion', 'symbolMapVersion');
  oneOf(value.variant, ['lean', 'jit']);
  bytesRef(value.code);
  bytesRef(value.imageData, undefined, 0);
  target(value.target);
  token(value.triple);
  requireImage(value.triple.startsWith('wasm' + value.target.pointerBits + '-'),
    'WIDTH', 'target triple does not match width');
  token(value.cpu);
  tokens(value.features);
  oneOf(value.eh, ['none', 'legacy', 'exnref']);
  bool(value.sjlj);
  if (value.sjlj) requireImage(value.eh !== 'none', 'SCHEMA', 'SjLj requires EH');
  fixedHex(value.julia, 20);
  digest(value.layout);
  digest(value.frameAbi);
  digest(value.identityAbi);
  requireImage(value.installerVersion === 1 && value.formatVersion === 1 && value.symbolMapVersion === 1,
    'VERSION', 'unsupported runtime ABI version');

  fields(value.jiAbi, 'version', 'os', 'arch', 'juliaVersion', 'gc', 'branch', 'commit');
  uint(value.jiAbi.version, 65535, 1);
  token(value.jiAbi.os);
  token(value.jiAbi.arch);
  token(value.jiAbi.juliaVersion);
  text(value.jiAbi.gc);
  text(value.jiAbi.branch, 0);
  requireImage(!value.jiAbi.gc.includes('\0') && !value.jiAbi.branch.includes('\0'),
    'SCHEMA', 'invalid .ji ABI field');
  fixedHex(value.jiAbi.commit, 20);

  eachOrdered(value.systemModules, moduleId, id => hex(utf8(moduleKey(id))));
  eachOrdered(value.symbols, symbol => {
    oneOf(symbol?.kind, ['function', 'data']);
    if (symbol.kind === 'function') {
      fields(symbol, 'kind', 'name', 'params', 'results');
      validateSignature(symbol);
    } else {
      fields(symbol, 'kind', 'name', 'size', 'align');
      uint(symbol.size, undefined, 1);
      alignment(symbol.align);
    }
    token(symbol.name);
  }, symbol => symbol.name);
  eachOrdered(value.libraries, lib => {
    fields(lib, 'name', 'product', 'adapter');
    token(lib.name);
    digest(lib.product);
    digest(lib.adapter);
  }, lib => lib.name);

  if (value.split !== null) {
    fields(value.split, 'layout', 'chunks');
    digest(value.split.layout);
    let remaining = value.imageData.length;
    const seen = new Set();
    for (const chunk of list(value.split.chunks, limits.list, 1)) {
      fields(chunk, 'name', 'length', 'sha256');
      name(chunk.name);
      digest(chunk.sha256);
      uint(chunk.length, remaining, 1);
      requireImage(chunk.name.endsWith('.' + chunk.sha256 + '.bin') && !seen.has(chunk.name),
        'SCHEMA', 'invalid split data name');
      seen.add(chunk.name);
      remaining -= chunk.length;
    }
    requireImage(remaining === 0, 'LENGTH', 'split data size mismatch');
  }
}

function dataProfile(value) {
  fields(value, 'cacheFlags', 'coverage', 'syntax');
  uint(value.cacheFlags, 255);
  requireImage((value.cacheFlags & 1) === 0 && ((value.cacheFlags >> 3) & 3) !== 3,
    'FLAGS', 'v1 requires standalone cache flags with known bounds policy');
  uint(value.coverage, 2);
  uint(value.syntax, 255);
}

function profile(value) {
  fields(value, 'ji', 'codeFlags', 'codegen', 'preferenceProfile', 'syntaxEdition');
  dataProfile(value.ji);
  uint(value.codeFlags, 255);
  requireImage((value.codeFlags & 1) === 0 && ((value.codeFlags >> 3) & 3) !== 3,
    'FLAGS', 'v1 code flags require known bounds and a clear native-image bit');
  tokens(value.codegen);
  token(value.preferenceProfile);
  fields(value.syntaxEdition, 'major', 'minor');
  requireImage(value.syntaxEdition.major === 1 &&
    Math.min(255, Math.max(0, uint(value.syntaxEdition.minor) - 13)) === value.ji.syntax,
  'FLAGS', 'syntax edition does not match the .ji syntax byte');
}

function graphNode(node) {
  fields(node, 'uuid', 'name', 'kind', 'version', 'tree', 'source', 'deps', 'weakDeps', 'extensions');
  uuid(node.uuid);
  requireImage(node.uuid !== zeroUuid, 'SCHEMA', 'request graph requires package UUIDs');
  name(node.name);
  oneOf(node.kind, ['package', 'stdlib']);
  if (node.version !== null) token(node.version);
  if (node.tree !== null) fixedHex(node.tree, 20);
  if (node.kind === 'package')
    requireImage(node.tree !== null && node.version !== null, 'SCHEMA', 'package tree and version required');
  digest(node.source);
  eachOrdered(node.deps, uuid, id => id);
  eachOrdered(node.weakDeps, uuid, id => id);
  const declared = new Set([...node.deps, ...node.weakDeps]);
  eachOrdered(node.extensions, extension => {
    fields(extension, 'name', 'triggers', 'eligible');
    name(extension.name);
    eachOrdered(extension.triggers, uuid, id => id);
    requireImage(extension.triggers.length > 0 && extension.triggers.every(id => declared.has(id)),
      'DEPENDENCY', 'extension trigger is missing from package dependencies');
    bool(extension.eligible);
  }, extension => hex(utf8(extension.name)));
}

function request(value) {
  fields(value, 'runtime', 'package', 'graph', 'profile', 'workload', 'compiler', 'llvm', 'recipe');
  digest(value.runtime);
  uuid(value.package);
  profile(value.profile);
  digest(value.workload);
  digest(value.compiler);
  digest(value.llvm);
  digest(value.recipe);
  eachOrdered(value.graph, graphNode, node => node.uuid);
  const graph = new Map(value.graph.map(node => [node.uuid, node]));
  requireImage(graph.has(value.package), 'DEPENDENCY', 'request lacks its package');
  requireImage(reachableGraph(graph, value.package).size === graph.size,
    'DEPENDENCY', 'request graph contains unreachable packages');
}

function reachableGraph(graph, root) {
  const seen = new Set([root]);
  const pending = [root];
  while (pending.length) {
    const node = graph.get(pending.pop());
    requireImage(node.deps.every(id => graph.has(id)), 'DEPENDENCY', 'request lacks a hard dependency');
    requireImage(node.extensions.every(e => !e.eligible || e.triggers.every(id => graph.has(id))),
      'DEPENDENCY', 'eligible extension lacks its trigger');
    for (const dependency of [...node.deps, ...node.weakDeps]) {
      if (graph.has(dependency) && !seen.has(dependency)) {
        seen.add(dependency);
        pending.push(dependency);
      }
    }
  }
  return seen;
}

function orderedModules(values, validate) {
  const seen = new Set();
  for (const value of list(values)) {
    const id = validate(value);
    const key = moduleKey(id);
    requireImage(!seen.has(key), 'DUPLICATE', 'duplicate module identity');
    seen.add(key);
  }
}

function manifest(value) {
  fields(value, 'runtime', 'request', 'target', 'profile', 'providers', 'required',
    'preferences', 'ji', 'chunks', 'omissions');
  digest(value.runtime);
  digest(value.request);
  target(value.target);
  profile(value.profile);
  digest(value.preferences);
  bytesRef(value.ji, limits.ji);
  orderedModules(value.providers, id => { moduleId(id); return id; });
  requireImage(value.providers.length !== 0, 'SCHEMA', 'missing primary provider');
  orderedModules(value.required, dep => {
    fields(dep, 'id', 'cache');
    moduleId(dep.id);
    if (dep.cache !== null) {
      fields(dep.cache, 'manifest', 'ji');
      digest(dep.cache.manifest);
      bytesRef(dep.cache.ji, limits.ji);
    }
    return dep.id;
  });

  let remaining = limits.group;
  for (const chunk of list(value.chunks, limits.chunks)) {
    bytesRef(chunk, limits.chunk);
    remaining -= chunk.length;
  }
  requireImage(remaining >= 0, 'LIMIT', 'chunk group too large');
  eachOrdered(value.omissions, omission => {
    fields(omission, 'ordinal', 'reason');
    uint(omission.ordinal, limits.ordinals, 1);
    oneOf(omission.reason, omissionReasons);
  }, omission => omission.ordinal);
}

const validators = Object.freeze({ runtime, request, manifest });

function typeTag(value) {
  if (value === null) return tags.nil;
  if (value === false) return tags.no;
  if (value === true) return tags.yes;
  if (typeof value === 'number') return tags.uint;
  if (typeof value === 'string') return tags.text;
  return Array.isArray(value) ? tags.list : tags.map;
}

function encodeValue(w, value, depth) {
  const tag = typeTag(value);
  requireImage(depth <= limits.depth && w.pos + (tag < tags.uint ? 1 : 5) <= w.bytes.length,
    'LIMIT', 'metadata too large or deeply nested');
  w.u8(tag);
  switch (tag) {
  case tags.uint: w.u32(uint(value)); break;
  case tags.text: {
    const bytes = utf8(value);
    requireImage(bytes.length <= limits.string && w.pos + 4 + bytes.length <= w.bytes.length,
      'LIMIT', 'metadata string too long');
    w.u32(bytes.length);
    w.raw(bytes);
    break;
  }
  case tags.list:
    w.u32(list(value).length);
    for (const item of value) encodeValue(w, item, depth + 1);
    break;
  case tags.map: {
    const keys = Object.keys(value).sort();
    w.u32(list(keys).length);
    for (const key of keys) {
      encodeValue(w, key, depth + 1);
      encodeValue(w, value[key], depth + 1);
    }
    break;
  }
  }
}

function decodeValue(r, depth) {
  requireImage(depth <= limits.depth, 'LIMIT', 'metadata too deeply nested');
  switch (r.u8()) {
  case tags.nil: return null;
  case tags.no: return false;
  case tags.yes: return true;
  case tags.uint: return r.u32();
  case tags.text: return string(r.take(uint(r.u32(), limits.string)));
  case tags.list: {
    const count = uint(r.u32(), limits.list);
    requireImage(count <= r.left, 'LENGTH', 'truncated metadata list');
    return Array.from({ length: count }, () => decodeValue(r, depth + 1));
  }
  case tags.map: {
    const count = uint(r.u32(), limits.list);
    requireImage(count <= Math.floor(r.left / 6), 'LENGTH', 'truncated metadata map');
    const entries = [];
    let prior = '';
    for (let i = 0; i < count; ++i) {
      const key = decodeValue(r, depth + 1);
      requireImage(typeof key === 'string' && /^[a-zA-Z][a-zA-Z0-9]*$/.test(key),
        'SCHEMA', 'invalid wire field name');
      requireImage(key > prior, 'ORDER', 'unordered or duplicate field');
      prior = key;
      entries.push([key, decodeValue(r, depth + 1)]);
    }
    return Object.fromEntries(entries);
  }
  default: requireImage(false, 'TYPE', 'unknown metadata type');
  }
}

function recordKind(kind) {
  requireImage(Object.hasOwn(recordKinds, kind), 'TYPE', 'unknown metadata record kind');
  return recordKinds[kind];
}

export function encodeRecord(kind, value) {
  const code = recordKind(kind);
  validators[kind](value);
  const w = new Writer(limits.metadata);
  w.raw(recordMagic);
  w.u16(1);
  w.u8(code);
  w.u8(0);
  w.u32(0);
  encodeValue(w, value, 0);
  w.view.setUint32(12, w.pos, true);
  return w.bytes.slice(0, w.pos);
}

export function decodeRecord(kind, bytes) {
  const code = recordKind(kind);
  const r = new Reader(bytes);
  requireImage(r.left <= limits.metadata, 'LIMIT', 'metadata too large');
  r.expect(recordMagic);
  requireImage(r.u16() === 1, 'VERSION', 'unknown metadata version');
  requireImage(r.u8() === code, 'TYPE', 'wrong metadata record kind');
  requireImage(r.u8() === 0, 'FLAGS', 'nonzero metadata flags');
  requireImage(r.u32() === bytes.length, 'LENGTH', 'metadata length mismatch');
  const value = decodeValue(r, 0);
  r.finish();
  validators[kind](value);
  return value;
}

export function recordDigest(kind, value) { return sha256(encodeRecord(kind, value)); }

// The guest's restore callback cannot suspend. Both drivers run the same
// checks in the same order, yielding only the bounded bytes to hash.
async function verify(checks, hash = sha256) {
  let step = checks.next();
  while (!step.done) step = checks.next(await hash(step.value));
  return step.value;
}

export function verifyPairSync(input, hash) {
  const checks = checkPair(input);
  let step = checks.next();
  while (!step.done) step = checks.next(hash(step.value));
  return step.value;
}

function* checkBlob(ref, bytes, label) {
  requireImage(bytesOf(bytes).length === ref.length, 'LENGTH', label + ' length mismatch');
  requireImage((yield bytes) === ref.sha256, 'HASH', label + ' hash mismatch');
}

function* authenticate(bytes, expected, code, message) {
  requireImage(bytesOf(bytes).length <= limits.metadata, 'LIMIT', 'metadata too large');
  requireImage((yield bytes) === expected, code, message);
}

export function verifyRuntime(input) {
  return verify(checkRuntime(input));
}

function* checkRuntime({ record, expectedRuntime, code, imageData }) {
  digest(expectedRuntime);
  yield* authenticate(record, expectedRuntime, 'RUNTIME', 'runtime descriptor hash mismatch');
  const r = decodeRecord('runtime', record);
  yield* checkBlob(r.code, code, 'boot code');
  yield* checkBlob(r.imageData, imageData, 'system data');
  requireImage(hasImagePrefix(code) === (r.split !== null), 'RUNTIME', 'runtime split mode mismatch');
  if (r.split !== null) {
    requireImage(hex(code.subarray(IMAGE_PREFIX_SIZE, IMAGE_PREFIX_SIZE + 32)) === r.split.layout,
      'RUNTIME', 'boot split layout mismatch');
    let offset = 0;
    for (const chunk of r.split.chunks) {
      yield* checkBlob(chunk, imageData.subarray(offset, offset + chunk.length), 'boot data chunk');
      offset += chunk.length;
    }
  }
  return r;
}

function cstring(r) {
  const rest = r.bytes.subarray(r.pos, r.pos + 257);
  const n = rest.indexOf(0);
  requireImage(n >= 0, 'JI', 'missing or oversized .ji ABI string');
  const result = string(r.take(n));
  r.u8();
  return result;
}

function readModules(r, providerHigh = null) {
  const ids = [];
  for (let size; (size = r.u32()) !== 0;) {
    requireImage(ids.length < limits.list, 'LIMIT', 'too many .ji modules');
    const moduleName = string(r.take(uint(size, 256, 1)));
    const hex64 = () => r.u64().toString(16).padStart(16, '0');
    const id = {
      name: moduleName,
      uuid: hex64() + hex64(),
      buildId: (providerHigh ?? hex64()) + hex64(),
    };
    ids.push(id);
  }
  orderedModules(ids, id => { moduleId(id); return id; });
  return ids;
}

// Julia remains responsible for checksums, staleness and deserialization.
export function readJiHeader(bytes, r) {
  const file = new Reader(bytes);
  requireImage(file.left <= limits.ji, 'LIMIT', '.ji too large');
  file.expect(jiMagic, 'JI');
  requireImage(file.u16() === r.jiAbi.version && file.u16() === 0xfeff &&
    file.u8() * 8 === r.target.pointerBits && cstring(file) === r.jiAbi.os &&
    cstring(file) === r.jiAbi.arch && cstring(file) === r.jiAbi.juliaVersion &&
    cstring(file) === r.jiAbi.gc, 'JI', '.ji ABI mismatch');
  requireImage(file.u32() === 1, 'JI', '.ji must be standalone incremental data');
  requireImage(cstring(file) === r.jiAbi.branch && cstring(file) === r.jiAbi.commit,
    'JI', '.ji build revision mismatch');
  const high = file.u32().toString(16).padStart(16, '0');
  const dataStart = file.u64(), dataEnd = file.u64();
  requireImage(dataStart < dataEnd && dataEnd <= BigInt(bytes.length), 'LENGTH', 'bad .ji data offsets');
  requireImage(dataStart >= BigInt(file.pos) && dataStart <= BigInt(limits.jiHeader), 'LIMIT', '.ji header out of range');
  const header = new Reader(bytes.subarray(file.pos, Number(dataStart)));
  const flags = { cacheFlags: header.u8(), coverage: header.u8(), syntax: header.u8() };
  dataProfile(flags);
  const providers = readModules(header, high);
  requireImage(providers.length > 0, 'JI', 'missing .ji providers');

  const dependencyBytes = header.u64();
  requireImage(dependencyBytes <= BigInt(header.left), 'LENGTH', 'truncated .ji dependency block');
  const deps = new Reader(header.take(Number(dependencyBytes)));
  for (let i = 0, size; (size = deps.u32()) !== 0; ++i) {
    requireImage(i < limits.jiFiles, 'LIMIT', 'too many .ji file dependencies');
    deps.take(size);
    deps.take(20); // file size, hash, and modification time
    const provider = deps.u32();
    requireImage(provider <= providers.length, 'JI', 'invalid .ji file dependency provider');
    if (provider) {
      for (let n; (n = deps.u32()) !== 0;) deps.take(n);
    }
  }
  const preferences = deps.take(deps.u32());
  deps.u64(); // source-text position
  deps.finish();
  const required = readModules(header);
  requireImage(header.u32() === 0, 'JI', '.ji clone targets must be empty');
  return { flags, providers, required, preferences };
}

function sameModule(a, b) {
  return a.uuid === b.uuid && a.name === b.name && a.buildId === b.buildId;
}

function sameModules(a, b) {
  return a.length === b.length && a.every((id, i) => sameModule(id, b[i]));
}

function sameFlags(a, b) {
  return a.cacheFlags === b.cacheFlags && a.coverage === b.coverage && a.syntax === b.syntax;
}

function sameProfile(a, b) {
  return sameFlags(a.ji, b.ji) && a.codeFlags === b.codeFlags && a.preferenceProfile === b.preferenceProfile &&
    a.syntaxEdition.major === b.syntaxEdition.major && a.syntaxEdition.minor === b.syntaxEdition.minor &&
    a.codegen.length === b.codegen.length && a.codegen.every((code, i) => code === b.codegen[i]);
}

// Call with authenticated hashes and immutable byte views.
export function verifyDataPair(input) {
  return verify(checkDataPair(input));
}

function* checkDataPair({ runtimeRecord, requestRecord, manifestRecord, expectedRuntime,
  expectedRequest, expectedManifest, ji }) {
  digest(expectedRuntime);
  digest(expectedRequest);
  digest(expectedManifest);
  yield* authenticate(runtimeRecord, expectedRuntime, 'RUNTIME', 'runtime descriptor hash mismatch');
  yield* authenticate(requestRecord, expectedRequest, 'REQUEST', 'request hash mismatch');
  yield* authenticate(manifestRecord, expectedManifest, 'HASH', 'manifest hash mismatch');
  const r = decodeRecord('runtime', runtimeRecord);
  const k = decodeRecord('request', requestRecord);
  const m = decodeRecord('manifest', manifestRecord);
  requireImage(k.runtime === expectedRuntime && m.runtime === expectedRuntime, 'RUNTIME', 'mixed runtime identities');
  requireImage(m.request === expectedRequest, 'REQUEST', 'mixed request identities');
  requireImage(m.target.pointerBits === r.target.pointerBits && m.target.tableBits === r.target.tableBits,
    'WIDTH', 'manifest target mismatch');
  requireImage(sameProfile(k.profile, m.profile), 'FLAGS', 'request and manifest profile mismatch');

  const sys = new Map(r.systemModules.map(id => [moduleKey(id), id]));
  const graph = new Map(k.graph.map(node => [node.uuid, node]));
  for (const dep of m.required) {
    const system = sys.get(moduleKey(dep.id));
    requireImage(system ? dep.cache === null && sameModule(system, dep.id) : dep.cache !== null,
      'DEPENDENCY', 'dependency does not match runtime supply');
    if (dep.cache !== null)
      requireImage(graph.get(dep.id.uuid)?.name === dep.id.name, 'DEPENDENCY', 'dependency absent from the request graph');
  }
  const primary = graph.get(k.package);
  requireImage(m.providers[0].uuid === primary.uuid && m.providers[0].name === primary.name,
    'JI', 'manifest provider does not match the request');
  yield* checkBlob(m.ji, ji, '.ji');
  const header = readJiHeader(ji, r);
  requireImage(sameModules(m.providers, header.providers), 'PROVIDER', '.ji provider order or ID mismatch');
  requireImage(sameModules(m.required.map(dep => dep.id), header.required),
    'DEPENDENCY', '.ji dependency order or ID mismatch');
  requireImage(sameFlags(m.profile.ji, header.flags), 'FLAGS', '.ji header flags mismatch');
  requireImage((yield header.preferences) === m.preferences, 'HASH', '.ji preferences hash mismatch');
  return { runtime: r, request: k, manifest: m };
}

export function verifyPair({ digest, ...input }) {
  return verify(checkPair(input), digest);
}

function* checkPair({ liveProfile, chunks, ...data }) {
  const { runtime: r, request: k, manifest: m } = yield* checkDataPair(data);
  profile(liveProfile);
  requireImage(sameProfile(m.profile, liveProfile), 'FLAGS', 'exact code profile mismatch');
  requireImage(m.chunks.length === 0 || r.identityAbi === identityAbiV1,
    'IDENTITY', 'unsupported companion identity ABI');
  requireImage(list(chunks, limits.chunks).length === m.chunks.length, 'LENGTH', 'chunk count mismatch');
  const decoded = [];
  const ordinals = new Set(m.omissions.map(omission => omission.ordinal));
  let slots = 0;
  for (let i = 0; i < chunks.length; ++i) {
    yield* checkBlob(m.chunks[i], chunks[i], 'companion');
    const c = decodeChunk(chunks[i]);
    requireImage(c.runtime === m.runtime, 'RUNTIME', 'chunk runtime mismatch');
    requireImage(c.request === m.request, 'REQUEST', 'chunk request mismatch');
    requireImage(c.ji === m.ji.sha256, 'JI', 'chunk .ji identity mismatch');
    requireImage(c.ordinal === i, 'ORDER', 'chunk index mismatch');
    checkChunkRuntime(c, r);
    slots += c.slots;
    requireImage(slots <= limits.slots, 'LIMIT', 'group slot limit exceeded');
    for (const entry of c.entries) {
      requireImage(!ordinals.has(entry.ordinal), 'DUPLICATE', 'duplicate installed or omitted CI ordinal');
      ordinals.add(entry.ordinal);
    }
    decoded.push(c);
  }
  return { runtime: r, request: k, manifest: m, chunks: decoded };
}

export function verifyDependency(parent, index, dependencyRecord, dependencyRequestRecord) {
  return verify(checkDependency(parent, index, dependencyRecord, dependencyRequestRecord));
}

function* checkDependency({ request, manifest }, index, dependencyRecord, dependencyRequestRecord) {
  const dep = manifest.required[uint(index, manifest.required.length - 1)];
  requireImage(dep.cache !== null, 'DEPENDENCY', 'dependency supplied by the runtime');
  yield* authenticate(dependencyRecord, dep.cache.manifest, 'DEPENDENCY', 'dependency manifest hash mismatch');
  const child = decodeRecord('manifest', dependencyRecord);
  requireImage(child.runtime === manifest.runtime, 'RUNTIME', 'dependency runtime mismatch');
  requireImage(child.ji.sha256 === dep.cache.ji.sha256 && child.ji.length === dep.cache.ji.length &&
    sameModule(child.providers[0], dep.id), 'DEPENDENCY', 'dependency generation mismatch');
  yield* authenticate(dependencyRequestRecord, child.request, 'DEPENDENCY', 'dependency request hash mismatch');
  const childRequest = decodeRecord('request', dependencyRequestRecord);
  requireImage(childRequest.runtime === child.runtime, 'RUNTIME', 'dependency request runtime mismatch');
  requireImage(childRequest.package === dep.id.uuid,
    'DEPENDENCY', 'dependency request does not match the selected generation');
  requireImage(sameProfile(childRequest.profile, child.profile), 'FLAGS', 'dependency request profile mismatch');

  const graph = new Map(request.graph.map(node => [node.uuid, node]));
  requireImage(graph.get(dep.id.uuid)?.name === dep.id.name, 'DEPENDENCY', 'dependency absent from the parent graph');
  const reachable = reachableGraph(graph, dep.id.uuid);
  const expected = request.graph.filter(node => reachable.has(node.uuid));
  // Decoded metadata maps have canonical key order.
  requireImage(JSON.stringify(childRequest.graph) === JSON.stringify(expected),
    'DEPENDENCY', 'dependency source or resolved graph mismatch');
  return child;
}
