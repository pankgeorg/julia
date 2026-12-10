// List the functions that wasm relocatable objects and archives define and
// export, with their wasm types.
//
//   node wasm-archive-functions.mjs [--check] FILE... > functions.txt
//
// Each line is a symbol name and its type, written as the result and then the
// parameters, with v (none), i (i32), j (i64), f (f32), d (f64) and ? (any
// other value type). With --check, also report every function that the files
// call by name, from one object to a function another object defines, with a
// type other than the definition's, and fail if there is one: the linker
// refuses such calls. Within one object the compiler has already matched a call
// to its definition. Calls through function pointers are not seen: the engine
// checks each against the callee's type when it is made, and traps on a
// mismatch.
import { readFileSync } from 'node:fs';

const LETTER = { 0x7f: 'i', 0x7e: 'j', 0x7d: 'f', 0x7c: 'd' };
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

function scanObject(bytes, out, calls) {
    const r = new Reader(bytes, 8);
    let types = [], nimported = 0;
    const imports = [];
    const localTypes = [], customs = [];
    while (!r.eof()) {
        const id = r.byte();
        const s = r.sub(r.leb());
        if (id === 1) {
            for (let n = s.leb(); n > 0; n--) {
                if (s.byte() !== 0x60) throw new Error('unsupported type form');
                const params = []; for (let k = s.leb(); k > 0; k--) params.push(LETTER[s.byte()] ?? '?');
                const results = []; for (let k = s.leb(); k > 0; k--) results.push(LETTER[s.byte()] ?? '?');
                types.push(results.length > 1 ? '?' : (results[0] ?? 'v') + params.join(''));
            }
        } else if (id === 2) {
            for (let n = s.leb(); n > 0; n--) {
                s.name();
                const field = s.name(), kind = s.byte();
                if (kind === 0) { imports.push([field, s.leb()]); nimported++; }
                else if (kind === 1) { s.byte(); limits(s); }
                else if (kind === 2) limits(s);
                else if (kind === 3) { s.byte(); s.byte(); }
                else if (kind === 4) { s.byte(); s.leb(); }
                else throw new Error('unsupported import kind ' + kind);
            }
        } else if (id === 3) {
            for (let n = s.leb(); n > 0; n--) localTypes.push(s.leb());
        } else if (id === 0) {
            customs.push(s);
        }
    }
    for (const s of customs) {
        if (s.name() !== 'linking') continue;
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
                    const name = defined || (flags & FLAG_EXPLICIT_NAME) ? p.name() : null;
                    if (skind === SYMBOL_FUNCTION && defined && !(flags & FLAG_LOCAL) && index >= nimported)
                        out.set(name, types[localTypes[index - nimported]]);
                    else if (skind === SYMBOL_FUNCTION && !defined)
                        calls.push([name ?? imports[index][0], types[imports[index][1]]]);
                }
            }
        }
    }
}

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
const check = process.argv[2] === '--check';
const files = process.argv.slice(check ? 3 : 2);
if (files.length === 0) {
    console.error('usage: node wasm-archive-functions.mjs [--check] FILE...');
    process.exit(2);
}
const out = new Map(), calls = [];
for (const file of files) {
    const bytes = readFileSync(file);
    const objects = Buffer.from(bytes.subarray(0, 8)).toString() === '!<arch>\n' ? archiveMembers(bytes) : [bytes];
    for (const object of objects)
        if (isWasm(object)) scanObject(object, out, calls);
}
for (const name of [...out.keys()].sort())
    console.log(name, out.get(name));
if (check) {
    const bad = new Map();
    for (const [name, type] of calls) {
        const def = out.get(name);
        if (def === undefined || def === type) continue;
        const key = `${name} called as ${type}, defined as ${def}`;
        bad.set(key, (bad.get(key) ?? 0) + 1);
    }
    for (const [key, n] of [...bad].sort())
        console.error(`${key} (${n} callers)`);
    if (bad.size) process.exit(1);
}
