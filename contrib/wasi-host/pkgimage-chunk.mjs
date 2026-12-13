// This file is a part of Julia. License is MIT: https://julialang.org/license

import {
  Reader, Writer, absent, alignment, bytesOf, equalBytes, hex, limits, oneOf, requireImage,
  uint, unhex, utf8,
} from './pkgimage-wire.mjs';

export const section = Object.freeze({ WASM: 1, IMPORTS: 2, DATA: 3, FIXUPS: 4, ROOTS: 5, ENTRIES: 6, STEPS: 7 });
export const binding = Object.freeze({ FUNCTION: 0, TABLE: 1, MEMORY: 2, STACK: 3, LONGJMP: 4 });
export const encoding = Object.freeze({ FIXED: 1, SLEB: 2, ULEB: 3, PCREL: 4 });
export const reference = Object.freeze({ ELEMENT_BASE: 1, CHUNK_SLOT: 2, IMPORT_SLOT: 3,
  DATA_ADDRESS: 4, ROOT_CELL: 5, STATIC_DATA: 6 });
export const root = Object.freeze({ CI_FRAME_CELL: 1, METHOD_LITERAL: 2, EDGE_MI: 3, EDGE_FUNCTION: 4 });
export const invoke = Object.freeze({ ARGS: 1, SPARAM: 3, SPECSIG: 5 });
export const returns = Object.freeze({ BOXED: 1, REGISTER: 2, SRET: 3, UNION: 4, GHOST: 5 });
export const omissionReasons = Object.freeze(['NO_IR', 'OWNER', 'IDENTITY', 'ABI', 'ROOT', 'EDGE',
  'UNSUPPORTED', 'PROFILE', 'LIMIT', 'REINFERRED']);

const chunkMagic = utf8('JLPICHNK');
const wasmMagic = Uint8Array.of(0, 97, 115, 109, 1, 0, 0, 0);
const headerSize = 128;
const dirSize = 16;
const importSize = 12, fixupSize = 24, rootSize = 8, entrySize = 48;
const valtypes = [0x7f, 0x7e, 0x7d, 0x7c, 0x7b, 0x70, 0x6f];
const wordType = bits => bits === 64 ? 0x7e : 0x7f;
const sameTypes = (a, b) => a.length === b.length && a.every((t, i) => t === b[i]);
const sameSig = (a, b) => sameTypes(a.params, b.params) && sameTypes(a.results, b.results);

function array(a, max) {
  requireImage(Array.isArray(a), 'SCHEMA', 'expected chunk array');
  requireImage(a.length <= max, 'LIMIT', 'chunk record count exceeds limit');
  return a;
}

export function validateSignature(sig) {
  for (const t of array(sig.params, 64)) oneOf(t, valtypes);
  for (const t of array(sig.results, 8)) oneOf(t, valtypes);
}

function checkWidth(chunk) {
  requireImage((chunk.pointerBits === 32 || chunk.pointerBits === 64) &&
    chunk.pointerBits === chunk.tableBits, 'WIDTH', 'unsupported chunk widths');
}

class WasmReader extends Reader {
  leb(bits, signed = false) {
    let value = 0n;
    for (let shift = 0n; shift < BigInt(bits); shift += 7n) {
      const byte = this.u8();
      value |= BigInt(byte & 127) << shift;
      if (byte < 128) {
        if (signed && byte & 64) value -= 1n << (shift + 7n);
        if ((signed ? BigInt.asIntN(bits, value) : BigInt.asUintN(bits, value)) === value) return value;
        break;
      }
    }
    requireImage(false, 'WASM', 'invalid Wasm LEB');
  }

  index() { return Number(this.leb(32)); }

  vector(max, read) {
    const n = this.index();
    requireImage(n <= max && n <= this.left, 'WASM', 'invalid Wasm vector length');
    return Array.from({ length: n }, read);
  }

  expectName(bytes) {
    requireImage(this.index() === bytes.length, 'WASM', 'invalid Wasm import name length');
    this.expect(bytes, 'WASM');
  }

  section(id) {
    requireImage(this.u8() === id, 'WASM', 'unexpected Wasm section');
    return new WasmReader(this.take(this.index()));
  }
}

function wasmImports(wasm, bindings, types, pointerBits) {
  const count = wasm.index();
  requireImage(count === bindings.length, 'WASM', 'wrong Wasm import count');
  const word = wordType(pointerBits);
  const widthFlag = pointerBits === 64 ? 4 : 0;
  let functions = 0;
  for (let i = 0; i < count; ++i) {
    const b = bindings[i];
    wasm.expectName(utf8('jit'));
    wasm.expectName(utf8(String(i)));
    requireImage(wasm.u8() === b.kind, 'WASM', 'Wasm import kind mismatch');
    switch (b.kind) {
    case binding.FUNCTION:
      requireImage(wasm.index() === b.type && b.type < types.length, 'SIGNATURE', 'wrong static function type');
      ++functions;
      break;
    case binding.TABLE:
      requireImage(wasm.u8() === 0x70 && wasm.u8() === widthFlag && wasm.index() === 0,
        'WASM', 'invalid table import type');
      break;
    case binding.MEMORY:
      requireImage(wasm.u8() === widthFlag && wasm.index() === 0, 'WASM', 'invalid memory import type');
      break;
    case binding.STACK:
      requireImage(wasm.u8() === word && wasm.u8() === 1, 'WASM', 'invalid stack global import type');
      break;
    case binding.LONGJMP:
      requireImage(wasm.u8() === 0 && wasm.index() === b.type && b.type < types.length &&
        sameSig(types[b.type], { params: [word], results: [] }), 'SIGNATURE', 'invalid longjmp tag type');
      break;
    }
  }
  wasm.finish();
  return functions;
}

function readWasm(chunk, module) {
  const wasm = new WasmReader(module);
  wasm.expect(wasmMagic, 'WASM');
  const typesSection = wasm.section(1);
  const types = typesSection.vector(limits.list, () => {
    requireImage(typesSection.u8() === 0x60, 'WASM', 'expected Wasm function type');
    const readType = () => oneOf(typesSection.u8(), valtypes);
    return { params: typesSection.vector(64, readType), results: typesSection.vector(8, readType) };
  });
  typesSection.finish();
  const functions = wasmImports(wasm.section(2), chunk.imports, types, chunk.pointerBits);
  const defs = wasm.section(3);
  const functionTypes = defs.vector(limits.slots, () => uint(defs.index(), types.length - 1));
  requireImage(functionTypes.length === chunk.slots, 'WASM', 'wrong Wasm function count');
  defs.finish();

  const globals = [];
  if (wasm.bytes[wasm.pos] === 6) {
    const section = wasm.section(6);
    globals.push(...section.vector(limits.list, () => {
      const type = oneOf(section.u8(), [0x7f, 0x7e, 0x7d, 0x7c]);
      oneOf(section.u8(), [0, 1]);
      requireImage(section.u8() === 0x41 + (0x7f - type), 'WASM', 'unsupported global initializer');
      const start = section.bytes.byteOffset - module.byteOffset + section.pos;
      if (type >= 0x7e) section.leb(type === 0x7e ? 64 : 32, true);
      else section.take(type === 0x7d ? 4 : 8);
      requireImage(section.u8() === 0x0b, 'WASM', 'missing end of global initializer');
      return { start, length: section.bytes.byteOffset - module.byteOffset + section.pos - 1 - start, type };
    }));
    section.finish();
  }

  const elem = wasm.section(9);
  requireImage(elem.index() === 1 && elem.index() === 0 &&
    elem.u8() === (chunk.tableBits === 64 ? 0x42 : 0x41), 'WASM', 'expected single active element segment');
  const elementBase = elem.bytes.byteOffset - module.byteOffset + elem.pos;
  requireImage(elem.leb(chunk.tableBits, true) === 0n && elem.u8() === 0x0b &&
    elem.index() === chunk.slots, 'WASM', 'invalid element initializer');
  for (let i = 0; i < chunk.slots; ++i)
    requireImage(elem.index() === functions + i, 'WASM', 'element is not a contiguous defined-function range');
  elem.finish();

  const bodySection = wasm.section(10);
  requireImage(bodySection.index() === chunk.slots, 'WASM', 'wrong Wasm body count');
  const bodies = [];
  for (let i = 0; i < chunk.slots; ++i) {
    const body = new WasmReader(bodySection.take(bodySection.index()));
    const localDecls = body.index();
    requireImage(localDecls <= limits.list && localDecls <= body.left, 'WASM', 'too many locals');
    for (let j = 0; j < localDecls; ++j) {
      body.index();
      oneOf(body.u8(), valtypes);
    }
    requireImage(body.left > 0 && body.bytes[body.bytes.length - 1] === 0x0b,
      'WASM', 'missing Wasm body end');
    bodies.push({ start: body.bytes.byteOffset - module.byteOffset + body.pos, length: body.left - 1 });
  }
  bodySection.finish();
  wasm.finish();
  return { types, functionTypes, elementBase, globals, bodies };
}

function checkImports(imports) {
  const seen = new Set();
  for (const b of array(imports, limits.imports)) {
    oneOf(b.kind, Object.values(binding));
    if (b.kind === binding.FUNCTION) {
      uint(b.symbol, limits.list - 1);
      uint(b.type, limits.list - 1);
    } else {
      requireImage(!seen.has(b.kind), 'DUPLICATE', 'duplicate singleton import');
      seen.add(b.kind);
      requireImage(b.symbol === null, 'SCHEMA', 'unexpected symbol on singleton import');
      if (b.kind === binding.LONGJMP) uint(b.type, limits.list - 1);
      else requireImage(b.type === null, 'SCHEMA', 'unexpected type index on singleton import');
    }
  }
  requireImage(seen.has(binding.TABLE) && seen.has(binding.MEMORY),
    'WASM', 'missing table or memory import');
}

function checkEntries(chunk, wasm) {
  const ordinals = new Set(), slots = new Set();
  const word = wordType(chunk.pointerBits);
  const jsig = { params: [word, word, 0x7f], results: [word] };
  const full = { params: [...jsig.params, word], results: [word] };
  let prior = 0;
  for (const entry of array(chunk.entries, limits.entries)) {
    uint(entry.ordinal, limits.ordinals, 1);
    requireImage(entry.ordinal > prior, 'ORDER', 'entry ordinals must increase');
    prior = entry.ordinal;
    ordinals.add(entry.ordinal);
    unhex(entry.witness, 32);
    oneOf(entry.returnAbi, Object.values(returns));
    oneOf(entry.invokeApi, Object.values(invoke));
    uint(entry.spec, chunk.slots - 1);
    const spec = wasm.types[wasm.functionTypes[entry.spec]];
    if (entry.invokeApi === invoke.SPECSIG) {
      uint(entry.invoke, chunk.slots - 1);
      const wrapper = wasm.types[wasm.functionTypes[entry.invoke]];
      requireImage(sameSig(wrapper, full), 'SIGNATURE', 'invalid invoke wrapper signature');
      requireImage(entry.spec !== entry.invoke && !slots.has(entry.invoke), 'DUPLICATE', 'duplicate invoke slot');
      slots.add(entry.invoke);
    } else {
      requireImage(entry.invoke === null && entry.returnAbi === returns.BOXED &&
        sameSig(spec, entry.invokeApi === invoke.ARGS ? jsig : full),
      'SIGNATURE', 'invalid builtin invoke declaration');
    }
    requireImage(!slots.has(entry.spec), 'DUPLICATE', 'duplicate spec slot');
    slots.add(entry.spec);
  }
  requireImage(ordinals.size > 0, 'LIMIT', 'a chunk must contain an entry');
  let kind = 0, index = 0;
  for (const item of array(chunk.roots, limits.roots)) {
    oneOf(item.kind, Object.values(root));
    if (item.kind === root.CI_FRAME_CELL)
      requireImage(ordinals.has(item.ordinal), 'ROOT', 'frame root has no entry in chunk');
    else
      requireImage(ordinals.size === 1 && kind && chunk.roots[0].kind === root.CI_FRAME_CELL &&
        uint(item.ordinal, limits.ordinals) > 0, 'ROOT', 'expected a single owner and one-based root index');
    requireImage(item.kind > kind || (item.kind === kind && item.ordinal > index), 'ORDER', 'unordered roots');
    kind = item.kind;
    index = item.ordinal;
  }
}

function bitLimit(n, width, signed) {
  return typeof n === 'bigint' && n === (signed ? BigInt.asIntN(width, n) : BigInt.asUintN(width, n));
}

function patchSize(f) {
  return f.encoding === encoding.SLEB || f.encoding === encoding.ULEB ? Math.ceil(f.width / 7) : f.width / 8;
}

function writeValue(bytes, at, f, value) {
  const length = patchSize(f);
  if (f.encoding === encoding.SLEB) value = BigInt.asIntN(f.width, value);
  const leb = f.encoding === encoding.SLEB || f.encoding === encoding.ULEB;
  const bits = leb ? 7n : 8n;
  const mask = (1n << bits) - 1n;
  for (let i = 0; i < length; ++i, value >>= bits)
    bytes[at + i] = Number(value & mask) | (leb && i + 1 < length ? 128 : 0);
}

function checkFixups(chunk, wasm) {
  const { pointerBits, tableBits, data, template, imports, roots } = chunk;
  let priorArea = 0, priorEnd = 0, wasmRangeIndex = 0, elementSeen = false;
  const ranges = [...wasm.globals, ...wasm.bodies];
  const usedRoots = new Set();
  for (const f of array(chunk.fixups, limits.relocations)) {
    oneOf(f.area, [section.WASM, section.DATA]);
    oneOf(f.encoding, Object.values(encoding));
    oneOf(f.target, Object.values(reference));
    const isSlot = f.target <= reference.IMPORT_SLOT;
    requireImage(f.width === (isSlot ? tableBits : pointerBits), 'WIDTH', 'wrong relocation width');
    requireImage(bitLimit(f.addend, f.width, true), 'OVERFLOW', 'addend exceeds signed target width');
    requireImage(f.encoding !== encoding.PCREL || (f.area === section.DATA && !isSlot),
      'FIXUP', 'relative relocation must be a data address in private data');
    const isLeb = f.encoding === encoding.SLEB || f.encoding === encoding.ULEB;
    requireImage(isLeb === (f.area === section.WASM), 'FIXUP', 'relocation encoding does not match area');
    const n = patchSize(f);
    const bytes = f.area === section.WASM ? template : data.bytes;
    uint(f.offset);
    requireImage(f.offset <= bytes.length && n <= bytes.length - f.offset,
      'FIXUP', 'relocation exceeds its section');
    requireImage(f.area > priorArea || (f.area === priorArea && f.offset >= priorEnd),
      'OVERLAP', 'overlapping or unordered fixups');
    priorArea = f.area;
    priorEnd = f.offset + n;

    uint(f.index);
    if (f.target === reference.ELEMENT_BASE) {
      requireImage(!elementSeen && f.area === section.WASM && f.offset === wasm.elementBase &&
        f.encoding === encoding.SLEB && f.index === 0, 'FIXUP', 'invalid element base fixup');
      elementSeen = true;
    } else if (f.area === section.WASM) {
      while (wasmRangeIndex < ranges.length && f.offset >= ranges[wasmRangeIndex].start + ranges[wasmRangeIndex].length)
        ++wasmRangeIndex;
      const range = ranges[wasmRangeIndex];
      requireImage(range && f.offset >= range.start && f.offset + n <= range.start + range.length,
        'FIXUP', 'Wasm relocation is outside a global initializer or body');
      if (range.type !== undefined)
        requireImage(f.offset === range.start && n === range.length && range.type === wordType(f.width) &&
          f.encoding === encoding.SLEB, 'FIXUP', 'invalid global initializer fixup');
    }

    if (isSlot || f.target === reference.ROOT_CELL)
      requireImage(f.addend === 0n, 'FIXUP', 'slot or root fixup must not have an addend');
    switch (f.target) {
    case reference.CHUNK_SLOT: uint(f.index, chunk.slots - 1); break;
    case reference.IMPORT_SLOT:
      requireImage(imports[f.index]?.kind === binding.FUNCTION, 'FIXUP', 'slot target is not a function import');
      break;
    case reference.DATA_ADDRESS:
      uint(f.index, data.bytes.length);
      requireImage(data.bytes.length > 0 && BigInt(f.index) + f.addend >= 0n &&
        BigInt(f.index) + f.addend <= BigInt(data.bytes.length), 'OVERFLOW', 'address exceeds data allocation');
      break;
    case reference.ROOT_CELL:
      requireImage(f.index < roots.length, 'ROOT', 'invalid frame-cell index');
      usedRoots.add(f.index);
      break;
    case reference.STATIC_DATA: uint(f.index, limits.list - 1); break;
    }

    const zero = new Uint8Array(n);
    writeValue(zero, 0, f, 0n);
    requireImage(equalBytes(bytes.subarray(f.offset, f.offset + n), zero),
      'FIXUP', 'relocation placeholder contains producer bits');
  }
  requireImage(elementSeen, 'FIXUP', 'missing element base fixup');
  requireImage(usedRoots.size === roots.length, 'ROOT', 'unused frame root');
}

function validateChunk(chunk) {
  checkWidth(chunk);
  uint(chunk.ordinal, limits.chunks - 1);
  uint(chunk.slots, limits.slots, 1);
  for (const hash of [chunk.runtime, chunk.request, chunk.ji]) unhex(hash, 32);
  requireImage(bytesOf(chunk.template).length <= limits.wasm &&
    bytesOf(chunk.data.bytes).length <= limits.data, 'LIMIT', 'chunk payload too large');
  alignment(chunk.data.align);
  requireImage(chunk.data.bytes.length > 0 || chunk.data.align === 1, 'SCHEMA', 'invalid empty data alignment');
  uint(chunk.step, limits.step);
  uint(chunk.stepOut, limits.step);
  checkImports(chunk.imports);
  const wasm = readWasm(chunk, chunk.template);
  checkEntries(chunk, wasm);
  checkFixups(chunk, wasm);
  return wasm;
}

function optional(index) { return index === absent ? null : index; }

function pack(sections, id, n, size, emit) {
  const w = new Writer(size);
  emit(w);
  sections.push({ id, count: n, bytes: w.finish() });
}

export function encodeChunk(c) {
  validateChunk(c);
  const sections = [{ id: section.WASM, count: 1, bytes: c.template }];
  pack(sections, section.IMPORTS, c.imports.length, importSize * c.imports.length, w => {
    for (const b of c.imports) {
      w.u32(b.kind);
      w.u32(b.symbol ?? absent);
      w.u32(b.type ?? absent);
    }
  });
  pack(sections, section.DATA, Number(c.data.bytes.length > 0), 8 + c.data.bytes.length, w => {
    w.u32(c.data.align);
    w.u32(c.data.bytes.length);
    w.raw(c.data.bytes);
  });
  pack(sections, section.FIXUPS, c.fixups.length, fixupSize * c.fixups.length, w => {
    for (const f of c.fixups) {
      w.u16(f.area);
      w.u8(f.encoding);
      w.u8(f.width);
      w.u32(f.offset);
      w.u32(f.target);
      w.u32(f.index);
      w.i64(f.addend);
    }
  });
  pack(sections, section.ROOTS, c.roots.length, rootSize * c.roots.length, w => {
    for (const r of c.roots) {
      w.u32(r.kind);
      w.u32(r.ordinal);
    }
  });
  pack(sections, section.ENTRIES, c.entries.length, entrySize * c.entries.length, w => {
    for (const e of c.entries) {
      w.u32(e.ordinal);
      w.u8(e.returnAbi);
      w.u8(e.invokeApi);
      w.u16(0);
      w.u32(e.spec);
      w.u32(e.invoke ?? absent);
      w.raw(unhex(e.witness, 32));
    }
  });
  pack(sections, section.STEPS, 1, 8, w => {
    w.u32(c.step);
    w.u32(c.stepOut);
  });

  let offset = headerSize + sections.length * dirSize;
  const total = offset + sections.reduce((sum, s) => sum + s.bytes.length, 0);
  requireImage(total <= limits.chunk, 'LIMIT', 'chunk too large');
  const w = new Writer(total);
  w.raw(chunkMagic);
  w.u16(1);
  w.u16(headerSize);
  w.u8(c.pointerBits);
  w.u8(c.tableBits);
  w.u16(sections.length);
  w.u32(total);
  w.u32(c.ordinal);
  w.u32(c.slots);
  w.u32(0);
  for (const hash of [c.runtime, c.request, c.ji]) w.raw(unhex(hash, 32));
  for (const s of sections) {
    w.u16(s.id);
    w.u16(0);
    w.u32(offset);
    w.u32(s.bytes.length);
    w.u32(s.count);
    offset += s.bytes.length;
  }
  for (const s of sections) w.raw(s.bytes);
  return w.finish();
}

function readDirectory(r, count) {
  let offset = headerSize + count * dirSize;
  const sections = [];
  const seen = new Set();
  for (let i = 0; i < count; ++i) {
    const id = oneOf(r.u16(), Object.values(section));
    requireImage(!seen.has(id), 'DUPLICATE', 'duplicate section');
    seen.add(id);
    requireImage(id === i + 1, 'ORDER', 'unordered sections');
    requireImage(r.u16() === 0, 'FLAGS', 'nonzero section flags');
    const start = r.u32(), length = r.u32(), n = r.u32();
    requireImage(start === offset && start <= r.bytes.length && length <= r.bytes.length - start,
      'LENGTH', 'invalid section range');
    offset += length;
    sections[id] = { r: new Reader(r.bytes.subarray(start, offset)), n };
  }
  requireImage(offset === r.bytes.length, 'LENGTH', 'unaccounted chunk bytes');
  return sections;
}

function records(sections, id, size, cap, read) {
  const { r, n } = sections[id];
  requireImage(n <= cap, 'LIMIT', 'section count exceeds limit');
  requireImage(r.left === size * n, 'LENGTH', 'section length/count mismatch');
  return Array.from({ length: n }, () => read(r));
}

export function decodeChunk(bytes) {
  const r = new Reader(bytes);
  requireImage(bytes.length <= limits.chunk, 'LIMIT', 'chunk too large');
  r.expect(chunkMagic);
  requireImage(r.u16() === 1, 'VERSION', 'unknown chunk version');
  requireImage(r.u16() === headerSize, 'LENGTH', 'wrong chunk header size');
  const c = { pointerBits: r.u8(), tableBits: r.u8() };
  checkWidth(c);
  const count = r.u16();
  requireImage(count === Object.keys(section).length && r.u32() === bytes.length,
    'LENGTH', 'bad chunk length or section count');
  c.ordinal = r.u32();
  c.slots = r.u32();
  requireImage(r.u32() === 0, 'FLAGS', 'nonzero chunk flags');
  c.runtime = hex(r.take(32));
  c.request = hex(r.take(32));
  c.ji = hex(r.take(32));
  const sections = readDirectory(r, count);
  requireImage(sections[section.WASM].n === 1, 'LENGTH', 'expected one Wasm template');
  c.template = sections[section.WASM].r.bytes;
  c.imports = records(sections, section.IMPORTS, importSize, limits.imports, r => ({
    kind: r.u32(), symbol: optional(r.u32()), type: optional(r.u32()),
  }));
  const data = sections[section.DATA];
  c.data = { align: data.r.u32(), bytes: data.r.take(data.r.u32()) };
  data.r.finish();
  requireImage(data.n === Number(c.data.bytes.length > 0), 'LENGTH', 'wrong data section count');
  c.fixups = records(sections, section.FIXUPS, fixupSize, limits.relocations, r => ({
    area: r.u16(), encoding: r.u8(), width: r.u8(), offset: r.u32(),
    target: r.u32(), index: r.u32(), addend: r.i64(),
  }));
  c.roots = records(sections, section.ROOTS, rootSize, limits.roots, r => ({
    kind: r.u32(), ordinal: r.u32(),
  }));
  c.entries = records(sections, section.ENTRIES, entrySize, limits.entries, r => {
    const e = { ordinal: r.u32(), returnAbi: r.u8(), invokeApi: r.u8() };
    requireImage(r.u16() === 0, 'FLAGS', 'nonzero entry flags');
    return { ...e, spec: r.u32(), invoke: optional(r.u32()), witness: hex(r.take(32)) };
  });
  const steps = records(sections, section.STEPS, 8, 1, r => [r.u32(), r.u32()]);
  requireImage(steps.length === 1, 'LENGTH', 'missing engine steps');
  [c.step, c.stepOut] = steps[0];
  validateChunk(c);
  return c;
}

export function checkChunkRuntime(chunk, runtime, wasm = validateChunk(chunk)) {
  requireImage(chunk.pointerBits === runtime.target.pointerBits && chunk.tableBits === runtime.target.tableBits,
    'WIDTH', 'chunk target mismatch');
  for (const b of chunk.imports) {
    if (b.kind === binding.FUNCTION) {
      const symbol = runtime.symbols[b.symbol];
      requireImage(symbol?.kind === 'function', 'UNRESOLVED', 'missing static function symbol');
      requireImage(sameSig(wasm.types[b.type], symbol), 'SIGNATURE', 'static function signature mismatch');
    }
    if (b.kind === binding.LONGJMP)
      requireImage(runtime.eh !== 'none' && runtime.sjlj, 'SIGNATURE', 'runtime lacks longjmp tag');
  }
  for (const f of chunk.fixups) {
    if (f.target !== reference.STATIC_DATA) continue;
    const symbol = runtime.symbols[f.index];
    requireImage(symbol?.kind === 'data', 'UNRESOLVED', 'missing static data symbol');
    requireImage(f.addend >= 0n && f.addend <= BigInt(symbol.size), 'OVERFLOW', 'static data addend outside symbol');
  }
}

function targetWord(value, bits, label) {
  requireImage(bitLimit(value, bits, false), 'OVERFLOW', label + ' exceeds unsigned target width');
  return value;
}

function checkAddress(base, size, align, bits) {
  targetWord(base, bits, 'address');
  requireImage(base > 0n && base % BigInt(align) === 0n, 'FIXUP', 'null or unaligned allocation');
  targetWord(base + BigInt(size) - 1n, bits, 'allocation end');
}

// The output is private scratch. This routine makes no changes to guest state.
export function prepareChunk(chunk, runtime, { first, dataBase, rootCells, symbolValues }) {
  const wasm = validateChunk(chunk);
  checkChunkRuntime(chunk, runtime, wasm);
  const { pointerBits, tableBits } = chunk;
  targetWord(first, tableBits, 'table base');
  targetWord(first + BigInt(chunk.slots), tableBits, 'table end');
  requireImage(first > 0n, 'FIXUP', 'missing table base');
  requireImage(array(rootCells, limits.roots).length === chunk.roots.length, 'ROOT', 'wrong frame-cell count');
  requireImage(array(symbolValues, limits.list).length === runtime.symbols.length, 'UNRESOLVED', 'wrong symbol count');
  if (chunk.data.bytes.length) checkAddress(dataBase, chunk.data.bytes.length, chunk.data.align, pointerBits);
  else requireImage(dataBase === null, 'SCHEMA', 'unexpected data allocation');
  const word = pointerBits / 8;
  const usedCells = new Set();
  for (const address of rootCells) {
    checkAddress(address, word, word, pointerBits);
    requireImage(!usedCells.has(address) && (dataBase === null || address + BigInt(word) <= dataBase ||
      address >= dataBase + BigInt(chunk.data.bytes.length)), 'ROOT', 'frame cell aliases another allocation');
    usedCells.add(address);
  }

  const bindings = chunk.imports.map(b => {
    if (b.kind !== binding.FUNCTION) return { kind: b.kind, slot: 0n };
    const slot = targetWord(symbolValues[b.symbol], tableBits, 'static function slot');
    requireImage(slot > 0n && slot < first, 'UNRESOLVED', 'static slot outside preexisting table');
    return { kind: b.kind, slot };
  });

  const module = new Uint8Array(chunk.template);
  const data = new Uint8Array(chunk.data.bytes);
  for (const f of chunk.fixups) {
    let base;
    switch (f.target) {
    case reference.ELEMENT_BASE: base = first; break;
    case reference.CHUNK_SLOT: base = first + BigInt(f.index); break;
    case reference.IMPORT_SLOT: base = bindings[f.index].slot; break;
    case reference.DATA_ADDRESS: base = dataBase + BigInt(f.index); break;
    case reference.ROOT_CELL: base = rootCells[f.index]; break;
    case reference.STATIC_DATA: {
      const symbol = runtime.symbols[f.index];
      base = symbolValues[f.index];
      checkAddress(base, symbol.size, symbol.align, pointerBits);
      break;
    }
    }
    let value = targetWord(base + f.addend, f.width, 'relocated value');
    if (f.encoding === encoding.PCREL) {
      value -= dataBase + BigInt(f.offset);
      requireImage(bitLimit(value, f.width, true), 'OVERFLOW', 'relative relocation out of range');
    }
    writeValue(f.area === section.WASM ? module : data, f.offset, f, value);
  }
  return { module, data, bindings };
}
