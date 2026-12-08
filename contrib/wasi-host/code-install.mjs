// This file is a part of Julia. License is MIT: https://julialang.org/license

export const CODE_INSTALL_IO = 41;
const VERSION = 1;
const HEADER = 48;
const BINDING = 16;
const REPLY = 16;
const CHUNK = 1024 * 1024;
const SLOTS = 65536;
const PROBE = 0, INSTALL = 1;
const OK = 0, UNAVAILABLE = 1, WIDTH = 3, CHUNK_LIMIT = 4;
const COMPILE_ERROR = 9, INSTANTIATE_ERROR = 10, PROTOCOL = 11;

const bindingKeys = ['', '__indirect_function_table', 'memory', '__stack_pointer', '__c_longjmp'];
const bindingKinds = ['function', 'table', 'memory', 'global', 'tag'];
const ns = (ms) => BigInt(Math.round(ms * 1e6));

function safeIndex(value) {
  const num = Number(value);
  if (!Number.isSafeInteger(num) || num < 0) throw new RangeError('invalid code installation range');
  return num;
}

function view(memory, address, length) {
  const p = safeIndex(address);
  const n = safeIndex(length);
  const buffer = memory.buffer;
  if (p > buffer.byteLength || n > buffer.byteLength - p) throw new RangeError('code installation range exceeds memory');
  return new DataView(buffer, p, n);
}

function overlaps(a, b) {
  return a.byteOffset < b.byteOffset + b.byteLength && b.byteOffset < a.byteOffset + a.byteLength;
}

class ModuleReader {
  constructor(view) {
    this.view = view;
    this.pos = 0;
  }

  byte() { return this.view.getUint8(this.pos++); }

  leb(bits, signed = false) {
    const width = BigInt(bits);
    let value = 0n;
    for (let shift = 0n; shift < width; shift += 7n) {
      const byte = this.byte();
      value |= BigInt(byte & 0x7f) << shift;
      if (byte < 0x80) {
        if (signed && byte & 0x40) value -= 1n << (shift + 7n);
        if ((signed ? BigInt.asIntN(bits, value) : BigInt.asUintN(bits, value)) === value) return value;
        break;
      }
    }
    throw new RangeError('invalid code installation module LEB');
  }

  u32() { return Number(this.leb(32)); }
  done() { return this.pos === this.view.byteLength; }

  section() {
    const size = this.u32();
    if (size > this.view.byteLength - this.pos) throw new RangeError('invalid code installation section size');
    const body = new DataView(this.view.buffer, this.view.byteOffset + this.pos, size);
    this.pos += size;
    return new ModuleReader(body);
  }
}

function moduleShape(view, is64, first, count, functionImports) {
  if (view.getUint32(0, true) !== 0x6d736100 || view.getUint32(4, true) !== 1) return false;
  const reader = new ModuleReader(view);
  reader.pos = 8;
  // Only the single active element segment can mutate a live import at instantiation.
  for (const kind of [1, 2, 3]) {
    if (reader.byte() !== kind) return false;
    const section = reader.section();
    if (kind === 3 && section.u32() !== count) return false;
  }
  let kind = reader.byte();
  if (kind === 6) {
    reader.section();
    kind = reader.byte();
  }
  if (kind !== 9) return false;
  const elem = reader.section();
  if (elem.u32() !== 1 || elem.u32() !== 0 || elem.byte() !== (is64 ? 0x42 : 0x41) ||
      BigInt.asUintN(is64 ? 64 : 32, elem.leb(is64 ? 64 : 32, true)) !== first ||
      elem.byte() !== 0x0b || elem.u32() !== count) return false;
  for (let i = 0; i < count; ++i)
    if (elem.u32() !== functionImports + i) return false;
  if (!elem.done() || reader.byte() !== 10) return false;
  return reader.section().u32() === count && reader.done();
}

// All engine mutation happens synchronously in the runtime's owning realm.
export function codeInstaller(exportsOf, is64, {
  reportError = () => {}, instantiate = (module, imports) => new WebAssembly.Instance(module, imports),
} = {}) {
  let staticSlots = null;
  const index = (i) => is64 ? BigInt(i) : Number(i);
  const pointer = (p) => is64 ? BigInt.asUintN(64, p) : p >>> 0;

  return function install(req, reqLen, res, resLen, token) {
    const live = exportsOf();
    const table = live?.__indirect_function_table;
    const memory = live?.memory;
    if (!(table instanceof WebAssembly.Table) || !(memory instanceof WebAssembly.Memory))
      return UNAVAILABLE;
    try {
      if (token !== 0n || reqLen < HEADER || reqLen > CHUNK || resLen !== REPLY)
        return PROTOCOL;
      const request = view(memory, pointer(req), reqLen);
      const reply = view(memory, pointer(res), resLen);
      if (overlaps(request, reply)) return PROTOCOL;
      const u32 = (offset) => request.getUint32(offset, true);
      const u64 = (offset) => request.getBigUint64(offset, true);
      const set = (offset, val) => reply.setBigUint64(offset, val, true);
      if (u32(0) !== VERSION || u32(44) !== 0)
        return PROTOCOL;
      if (u32(8) !== (is64 ? 64 : 32))
        return WIDTH;

      const op = u32(4), count = u32(12), first = u64(16);
      const address = u64(24), bytes = u64(32), bindings = u32(40);
      if (reqLen !== HEADER + bindings * BINDING || (op !== INSTALL && (bindings || address || bytes)))
        return PROTOCOL;
      if (op === PROBE) {
        if (first !== 0n || count !== 0) return PROTOCOL;
        set(0, 0n);
        set(8, 0n);
        staticSlots ??= BigInt(table.length);
        return OK;
      }
      if (op !== INSTALL || bytes === 0n || count === 0 || count > SLOTS ||
          staticSlots === null || first < staticSlots || first + BigInt(count) !== BigInt(table.length))
        return PROTOCOL;
      if (bytes > BigInt(CHUNK))
        return CHUNK_LIMIT;
      for (let k = 0; k < count; ++k)
        if (table.get(index(first + BigInt(k))) !== null) return PROTOCOL;

      const moduleView = view(memory, address, bytes);
      if (overlaps(request, moduleView) || overlaps(reply, moduleView)) return PROTOCOL;
      const imports = Object.create(null);
      const kinds = [];
      const seen = new Set();
      let functionImports = 0;
      for (let i = 0; i < bindings; ++i) {
        const pos = HEADER + i * BINDING;
        const kind = u32(pos);
        const slot = u64(pos + 8);
        if (kind >= bindingKeys.length || u32(pos + 4) !== 0 || (kind !== 0 && slot !== 0n))
          return PROTOCOL;
        if (kind === 0) {
          if (slot >= first) return PROTOCOL;
          ++functionImports;
        } else {
          if (seen.has(kind)) return PROTOCOL;
          seen.add(kind);
        }
        const value = kind === 0 ? table.get(index(slot)) : live[bindingKeys[kind]];
        if (value == null || (kind === 0 && typeof value !== 'function'))
          return PROTOCOL;
        imports[i] = value;
        kinds.push(bindingKinds[kind]);
      }

      if (!seen.has(1) || !seen.has(2) || !moduleShape(moduleView, is64, first, count, functionImports))
        return PROTOCOL;
      set(0, 0n);
      set(8, 0n);
      let module;
      const before = performance.now();
      try {
        module = new WebAssembly.Module(new Uint8Array(moduleView.buffer, moduleView.byteOffset, moduleView.byteLength));
      } catch (error) {
        reportError(error);
        set(0, ns(performance.now() - before));
        return COMPILE_ERROR;
      }
      const compiled = performance.now();
      set(0, ns(compiled - before));
      const declared = WebAssembly.Module.imports(module);
      if (declared.length !== bindings ||
          declared.some((imp, i) => imp.module !== 'jit' || imp.name !== String(i) || imp.kind !== kinds[i]))
        return PROTOCOL;
      try {
        instantiate(module, { jit: imports });
        for (let k = 0; k < count; ++k) {
          if (typeof table.get(index(first + BigInt(k))) !== 'function')
            throw new Error('incomplete code installation');
        }
      } catch (error) {
        reportError(error);
        set(8, ns(performance.now() - compiled));
        return INSTANTIATE_ERROR;
      }
      set(8, ns(performance.now() - compiled));
      return OK;
    } catch (e) {
      if (e instanceof TypeError || e instanceof RangeError) return PROTOCOL;
      throw e;
    }
  };
}
