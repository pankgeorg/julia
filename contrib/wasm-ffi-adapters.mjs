// Generate the foreign-call adapters of a wasm module from its relocatable
// objects and archives, as C for the target compiler.
//
//   node wasm-ffi-adapters.mjs [--slots N] FILE... > adapters.c
//
// wasm checks the exact type of every indirect call, and a C function pointer
// carries no environment, so Julia code that runs without a compiler calls C
// and is called back from C through functions of fixed wasm types:
//
// - a call adapter for the type of every function the objects define and
//   export, which calls a function pointer of that type with arguments taken
//   from an array of 64-bit slots;
// - a pool of N callback functions for the type of every `call_indirect` the
//   objects contain, each of which passes its arguments and its slot number to
//   `jl_ffi_callback` (src/runtime_ccall.c).
//
// Types are written as the result and then the parameters, with v (none),
// i (i32), j (i64), f (f32) and d (f64). The output defines `jl_ffi_adapters`,
// whose layout src/runtime_ccall.c reads.
import { closeSync, fstatSync, openSync, readSync } from 'node:fs';

// A relocatable image can exceed readFileSync's 2 GiB limit.
function readObject(file) {
    const fd = openSync(file, 'r');
    try {
        const bytes = Buffer.allocUnsafe(fstatSync(fd).size);
        for (let at = 0; at < bytes.length;) {
            const count = readSync(fd, bytes, at, Math.min(bytes.length - at, 16 * 1024 * 1024), null);
            if (!count) throw new Error(`unexpected end of file: ${file}`);
            at += count;
        }
        return bytes;
    } finally {
        closeSync(fd);
    }
}

const LETTER = { 0x7f: 'i', 0x7e: 'j', 0x7d: 'f', 0x7c: 'd' };
// relocation types followed by an addend (tool-conventions, Linking.md)
const RELOC_ADDEND = new Set([3, 4, 5, 8, 9, 11, 14, 15, 16, 17, 21, 22, 23, 25]);
const R_WASM_TYPE_INDEX_LEB = 6;
const OP_CALL_INDIRECT = 0x11, OP_RETURN_CALL_INDIRECT = 0x13;
const SYMTAB = 8, SYMBOL_FUNCTION = 0, SYMBOL_DATA = 1, SYMBOL_SECTION = 3;
const FLAG_LOCAL = 0x02, FLAG_UNDEFINED = 0x10, FLAG_EXPLICIT_NAME = 0x40;

class Reader {
    constructor(bytes, pos = 0, end = bytes.length) { this.b = bytes; this.pos = pos; this.end = end; }
    eof() { return this.pos >= this.end; }
    byte() { return this.b[this.pos++]; }
    leb() {
        let result = 0n, shift = 0n, byte;
        do { byte = this.b[this.pos++]; result |= BigInt(byte & 0x7f) << shift; shift += 7n; } while (byte & 0x80);
        return Number(result);
    }
    name() { const n = this.leb(); const s = Buffer.from(this.b.subarray(this.pos, this.pos + n)).toString(); this.pos += n; return s; }
    sub(n) { const r = new Reader(this.b, this.pos, this.pos + n); this.pos += n; return r; }
}

function limits(r) { const flags = r.leb(); r.leb(); if (flags & 1) r.leb(); }

// The types of an object's exported function definitions and of its indirect calls.
function scanObject(bytes, out) {
    const r = new Reader(bytes, 8);
    let types = [], nimported = 0, localTypes = [], code = null;
    const sections = [];
    const customs = [];
    while (!r.eof()) {
        const id = r.byte();
        const s = r.sub(r.leb());
        sections.push(s);
        if (id === 1) {
            types = [];
            for (let n = s.leb(); n > 0; n--) {
                if (s.byte() !== 0x60) throw new Error('unsupported type form');
                const params = []; for (let k = s.leb(); k > 0; k--) params.push(LETTER[s.byte()] ?? '?');
                const results = []; for (let k = s.leb(); k > 0; k--) results.push(LETTER[s.byte()] ?? '?');
                types.push(results.length > 1 ? '?' : (results[0] ?? 'v') + params.join(''));
            }
        } else if (id === 2) {
            for (let n = s.leb(); n > 0; n--) {
                s.name(); s.name();
                const kind = s.byte();
                if (kind === 0) { s.leb(); nimported++; }
                else if (kind === 1) { s.byte(); limits(s); }
                else if (kind === 2) limits(s);
                else if (kind === 3) { s.byte(); s.byte(); }
                else if (kind === 4) { s.byte(); s.leb(); }
                else throw new Error('unsupported import kind ' + kind);
            }
        } else if (id === 3) {
            for (let n = s.leb(); n > 0; n--) localTypes.push(s.leb());
        } else if (id === 10) {
            code = s;
        } else if (id === 0) {
            customs.push(s);
        }
    }
    for (const s of customs) {
        const name = s.name();
        if (name === 'linking') {
            if (s.leb() !== 2) throw new Error('unsupported linking metadata version');
            while (!s.eof()) {
                const kind = s.byte();
                const p = s.sub(s.leb());
                if (kind !== SYMTAB) continue;
                for (let n = p.leb(); n > 0; n--) {
                    const skind = p.byte(), flags = p.leb();
                    const defined = !(flags & FLAG_UNDEFINED);
                    if (skind === SYMBOL_DATA) {
                        p.name();
                        if (defined) { p.leb(); p.leb(); p.leb(); }
                    } else if (skind === SYMBOL_SECTION) {
                        p.leb();
                    } else {
                        const index = p.leb();
                        if (defined || (flags & FLAG_EXPLICIT_NAME)) p.name();
                        if (skind === SYMBOL_FUNCTION && defined && !(flags & FLAG_LOCAL) && index >= nimported)
                            out.calls.add(types[localTypes[index - nimported]]);
                    }
                }
            }
        } else if (name === 'reloc.CODE' && code !== null) {
            s.leb(); // the code section's index
            for (let n = s.leb(); n > 0; n--) {
                const type = s.byte(), offset = s.leb(), index = s.leb();
                if (RELOC_ADDEND.has(type)) s.leb();
                if (type !== R_WASM_TYPE_INDEX_LEB) continue;
                const op = code.b[code.pos + offset - 1];
                if (op === OP_CALL_INDIRECT || op === OP_RETURN_CALL_INDIRECT)
                    out.callbacks.add(types[index]);
            }
        }
    }
}

// The members of a Unix archive.
function* archiveMembers(bytes) {
    let pos = 8;
    while (pos + 60 <= bytes.length) {
        const name = Buffer.from(bytes.subarray(pos, pos + 16)).toString().trim();
        const size = parseInt(Buffer.from(bytes.subarray(pos + 48, pos + 58)).toString().trim(), 10);
        const data = bytes.subarray(pos + 60, pos + 60 + size);
        if (name !== '/' && name !== '//' && name !== '/SYM64/') yield data;
        pos += 60 + size + (size & 1);
    }
}

const isWasm = b => b.length >= 8 && b[0] === 0 && b[1] === 0x61 && b[2] === 0x73 && b[3] === 0x6d;
const args = process.argv.slice(2);
let nslots = 16;
const files = [];
for (let i = 0; i < args.length; i++) {
    if (args[i] === '--slots') nslots = parseInt(args[++i], 10);
    else files.push(args[i]);
}
if (files.length === 0 || !(nslots > 0)) {
    console.error('usage: node wasm-ffi-adapters.mjs [--slots N] FILE...');
    process.exit(2);
}
const found = { calls: new Set(), callbacks: new Set() };
let nobjects = 0;
for (const file of files) {
    const bytes = readObject(file);
    const objects = Buffer.from(bytes.subarray(0, 8)).toString() === '!<arch>\n' ? [...archiveMembers(bytes)] : [bytes];
    for (const object of objects) {
        if (!isWasm(object)) continue;
        scanObject(object, found);
        nobjects++;
    }
}
// Engines refuse a function type of more parameters (src/wasm-limits.h), so no
// adapter or callback of such a type is generated; a module whose objects use
// one fails to compile anyway.
const MAX_PARAMS = 1000;
const wide = new Set([...found.calls, ...found.callbacks].filter(t => t !== undefined && t.length - 1 > MAX_PARAMS));
for (const t of wide)
    console.error(`wasm-ffi-adapters: no adapter for a function type of ${t.length - 1} parameters (engines accept at most ${MAX_PARAMS})`);
const valid = t => t !== undefined && !t.includes('?') && !wide.has(t);
const callbacks = [...found.callbacks].filter(valid).sort();
// a callback is also called through the adapter of its type
const calls = [...new Set([...found.calls, ...callbacks])].filter(valid).sort();

const CTYPE = { v: 'void', i: 'int32_t', j: 'int64_t', f: 'float', d: 'double' };
const FROM = { i: x => `(int32_t)${x}`, j: x => `(int64_t)${x}`, f: x => `jl_ffi_f32(${x})`, d: x => `jl_ffi_f64(${x})` };
const TO = { i: x => `(uint32_t)${x}`, j: x => `(uint64_t)${x}`, f: x => `jl_ffi_f32_bits(${x})`, d: x => `jl_ffi_f64_bits(${x})` };
const lines = [];
const emit = s => lines.push(s);
emit(`// Generated by contrib/wasm-ffi-adapters.mjs from ${nobjects} objects: ${calls.length} call adapters,`);
emit(`// ${callbacks.length} callback types with ${nslots} functions each.`);
emit('#include <stddef.h>');
emit('#include <stdint.h>');
emit('#include <string.h>');
emit('typedef uint64_t (*jl_ffi_call_adapter_t)(void *f, const uint64_t *args);');
emit('typedef struct { const char *type; jl_ffi_call_adapter_t call; } jl_ffi_call_t;');
emit('typedef struct { const char *type; void *const *functions; } jl_ffi_callback_pool_t;');
emit('typedef struct { const jl_ffi_call_t *calls; size_t ncalls; const jl_ffi_callback_pool_t *pools; size_t npools; size_t nslots; } jl_ffi_adapters_t;');
emit('uint64_t jl_ffi_callback(size_t slot, const uint64_t *args);');
emit('static inline float jl_ffi_f32(uint64_t x) { uint32_t b = (uint32_t)x; float v; memcpy(&v, &b, 4); return v; }');
emit('static inline double jl_ffi_f64(uint64_t x) { double v; memcpy(&v, &x, 8); return v; }');
emit('static inline uint64_t jl_ffi_f32_bits(float v) { uint32_t b; memcpy(&b, &v, 4); return b; }');
emit('static inline uint64_t jl_ffi_f64_bits(double v) { uint64_t b; memcpy(&b, &v, 8); return b; }');
for (const t of calls) {
    const r = t[0], ps = [...t.slice(1)];
    const call = `((${CTYPE[r]} (*)(${ps.map(p => CTYPE[p]).join(', ') || 'void'}))f)(${ps.map((p, k) => FROM[p](`a[${k}]`)).join(', ')})`;
    emit(`static uint64_t jl_ffi_call_${t}(void *f, const uint64_t *a) { (void)a; ${r === 'v' ? `${call}; return 0;` : `return ${TO[r](call)};`} }`);
}
emit(`static const jl_ffi_call_t jl_ffi_calls[] = {`);
for (const t of calls) emit(`    {"${t}", jl_ffi_call_${t}},`);
emit('};');
callbacks.forEach((t, pool) => {
    const r = t[0], ps = [...t.slice(1)];
    const params = ps.map((p, k) => `${CTYPE[p]} x${k}`).join(', ') || 'void';
    for (let k = 0; k < nslots; k++) {
        const slot = pool * nslots + k;
        const pack = ps.length ? `uint64_t a[${ps.length}] = {${ps.map((p, n) => TO[p](`x${n}`)).join(', ')}}; ` : 'const uint64_t *a = NULL; ';
        const call = `jl_ffi_callback(${slot}, a)`;
        emit(`static ${CTYPE[r]} jl_ffi_callback_${t}_${k}(${params}) { ${pack}${r === 'v' ? `${call};` : `return ${FROM[r](call)};`} }`);
    }
    emit(`static void *const jl_ffi_pool_${t}[] = {${Array.from({ length: nslots }, (_, k) => `(void*)jl_ffi_callback_${t}_${k}`).join(', ')}};`);
});
if (callbacks.length) {
    emit('static const jl_ffi_callback_pool_t jl_ffi_pools[] = {');
    for (const t of callbacks) emit(`    {"${t}", jl_ffi_pool_${t}},`);
    emit('};');
}
emit(`const jl_ffi_adapters_t jl_ffi_adapters = {jl_ffi_calls, ${calls.length}, ${callbacks.length ? 'jl_ffi_pools' : 'NULL'}, ${callbacks.length}, ${nslots}};`);
process.stdout.write(lines.join('\n') + '\n');
