// The C declarations of the functions a wasm module links, as wasm types, read
// through the target compiler: whether each is variadic, and where its fixed
// parameters end.
//
//   node wasm-ffi-declarations.mjs --cc CLANG --names FILE [--include HEADER]...
//                         [--probe-include HEADER]... [--source FILE]...
//                         [--depfile FILE --dep-target TARGET] -- CFLAGS...
//
// FILE lists function names, one per line. A translation unit includes each
// HEADER and takes the address of each name; the compiler's LLVM IR for it
// declares the function the name refers to (through any macro) with its C ABI
// parameters. Each SOURCE, a file the library is compiled from, is compiled to
// LLVM IR as well, and its external definitions are read the same way, so that a
// function declared only where it is defined is found. Headers passed with
// --probe-include are added if they compile with the headers included so far.
//
// Prints "name type" for every name found, the type written as the runtime
// reads it: the letter of the result ('v' none, 'i' i32, 'j' i64, 'f' f32,
// 'd' f64), the letters of the parameters, and for a variadic function '.' after
// the fixed ones, standing for the pointer the variable arguments are passed
// through. A name is left out, its declaration not known, when nothing declares
// it, when a header defines it inline, when a parameter has no wasm value type,
// or when it is found with two different types. CFLAGS select the target
// (--target=wasm32-* or wasm64-*) and the include paths and macros the headers
// and sources need.
import { spawnSync } from 'node:child_process';
import { readFileSync, writeFileSync, mkdtempSync, renameSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const argv = process.argv.slice(2);
let cc = null, namesFile = null, depfile = null, depTarget = null;
const headers = [], optionalHeaders = [], sources = [], cflags = [];
for (let i = 0; i < argv.length; i++) {
  if (argv[i] === '--cc') cc = argv[++i];
  else if (argv[i] === '--names') namesFile = argv[++i];
  else if (argv[i] === '--include') headers.push(argv[++i]);
  else if (argv[i] === '--probe-include') optionalHeaders.push(argv[++i]);
  else if (argv[i] === '--source') sources.push(argv[++i]);
  else if (argv[i] === '--depfile') depfile = argv[++i];
  else if (argv[i] === '--dep-target') depTarget = argv[++i];
  else if (argv[i] === '--') { cflags.push(...argv.slice(i + 1)); break; }
  else throw new Error(`unknown argument ${argv[i]}`);
}
if (!cc || !namesFile)
  throw new Error('usage: --cc CLANG --names FILE [--include HEADER]... [--probe-include HEADER]... [--source FILE]... [--depfile FILE --dep-target TARGET] -- CFLAGS...');
if (Boolean(depfile) !== Boolean(depTarget) || (depfile && (sources.length || !(headers.length || optionalHeaders.length))))
  throw new Error('dependency output requires a header scan and both --depfile and --dep-target');
const names = readFileSync(namesFile, 'utf8').split('\n').map(s => s.trim()).filter(s => s.length > 0);
const wanted = new Set(names);
const target = spawnSync(cc, [...cflags, '-print-target-triple'], { encoding: 'utf8' });
const width = target.stdout?.match(/^wasm(32|64)-/);
if (target.status !== 0 || !width)
  throw new Error(`expected a WebAssembly compiler target: ${target.error ?? target.stderr ?? target.stdout}`);
const ptr = width[1] === '64' ? 'j' : 'i';

function compile(file, extra) {
  return spawnSync(cc, [...cflags, '-w', '-ferror-limit=0', '-fno-color-diagnostics', ...extra, file],
                   { encoding: 'utf8', maxBuffer: 1 << 30 });
}

// split at the commas outside brackets
function split(s) {
  const out = []; let depth = 0, cur = '';
  for (const ch of s) {
    if ('(<{['.includes(ch)) depth++;
    if (')>}]'.includes(ch)) depth--;
    if (ch === ',' && depth === 0) { out.push(cur.trim()); cur = ''; } else cur += ch;
  }
  if (cur.trim().length > 0) out.push(cur.trim());
  return out;
}
function letters(type) {
  if (type === 'ptr') return ptr;
  if (type === 'float') return 'f';
  if (type === 'double') return 'd';
  if (type === 'i128' || type === 'fp128') return 'jj';
  const m = type.match(/^i(\d+)$/);
  if (m) return Number(m[1]) <= 32 ? 'i' : Number(m[1]) === 64 ? 'j' : null;
  return null;
}
const RESULT_TYPES = /^(void|ptr|float|double|i1|i8|i16|i32|i64|i128|fp128)$/;
// the type of an IR function from the text before its name and its parameters;
// the wasm backend returns a 128-bit result through a pointer before the
// parameters
function irType(before, params) {
  const rtype = before.trim().split(/\s+/).filter(t => RESULT_TYPES.test(t)).pop();
  if (rtype === undefined) return null;
  let type = rtype === 'void' ? 'v' : rtype === 'i128' || rtype === 'fp128' ? 'v' + ptr : letters(rtype);
  let variadic = false;
  for (const p of split(params)) {
    if (p === '...') { variadic = true; continue; }
    const l = letters(p.split(/\s+/)[0]);
    if (l === null) return null;
    type += l;
  }
  return type + (variadic ? '.' : '');
}

const found = new Map(), conflicting = new Set();
function record(name, type) {
  if (!wanted.has(name)) return;
  if (type === null || (found.has(name) && found.get(name) !== type)) { conflicting.add(name); return; }
  found.set(name, type);
}

const dir = mkdtempSync(join(process.env.TMPDIR || tmpdir(), 'ffi-decl-'));
try {
  if (headers.length > 0 || optionalHeaders.length > 0) {
    const source = join(dir, 'decl.c');
    const include = h => `#include ${/^[<"]/.test(h) ? h : `"${h}"`}\n`;
    let prelude = headers.map(include).join('');
    for (const header of optionalHeaders) {
      const candidate = prelude + include(header);
      writeFileSync(source, candidate);
      if (compile(source, ['-std=gnu2x', '-fsyntax-only']).status === 0)
        prelude = candidate;
    }
    const preludeLines = prelude.split('\n').length - 1;
    const write = list => writeFileSync(source, prelude +
      list.map((n, k) => `void *jl_ffi_decl_${k}(void) { return (void*)&${n}; }\n`).join(''));
    // a name whose reference does not compile is not declared as a function
    write(names);
    const check = compile(source, ['-std=gnu2x', '-fsyntax-only']);
    const failing = new Set();
    for (const line of check.stderr.split('\n')) {
      if (!/ error: /.test(line)) continue;
      const m = line.match(/decl\.c:(\d+):\d+: error:/);
      const k = m ? Number(m[1]) - preludeLines - 1 : -1;
      if (k < 0) throw new Error(`the headers do not compile:\n${check.stderr.slice(0, 4000)}`);
      failing.add(k);
    }
    const declared = names.filter((_, k) => !failing.has(k));
    write(declared);
    const deps = join(dir, 'decl.d');
    const depFlags = depfile ? ['-MD', '-MP', '-MF', deps, '-MQ', depTarget] : [];
    const ir = compile(source, ['-std=gnu2x', '-S', '-emit-llvm', '-O0', '-o', '-', ...depFlags]);
    if (ir.status !== 0) throw new Error(`the declarations do not compile:\n${ir.stderr.slice(0, 4000)}`);
    if (depfile) {
      // The generated translation unit vanishes after this scan.
      writeFileSync(depfile + '.tmp', readFileSync(deps, 'utf8').replace(source.replaceAll(' ', '\\ '), ''));
      renameSync(depfile + '.tmp', depfile);
    }
    const lines = ir.stdout.split('\n');
    const target = new Map(), declarations = new Map(), defined = new Set();
    for (let i = 0; i < lines.length; i++) {
      let m = lines[i].match(/^define .*@jl_ffi_decl_(\d+)\(\)/);
      if (m) {
        for (let j = i + 1; j < lines.length && lines[j] !== '}'; j++) {
          const r = lines[j].match(/^\s*ret ptr @(?:"([^"]+)"|([^\s,]+))(?:, ![^\n]+)?\s*$/);
          if (r) target.set(Number(m[1]), r[1] ?? r[2]);
        }
        continue;
      }
      m = lines[i].match(/^declare (.*?)@("?)([^\s"(]+)\2\((.*)\)[^)]*$/);
      if (m) { declarations.set(m[3], irType(m[1], m[4])); continue; }
      m = lines[i].match(/^define .*@("?)([^\s"(]+)\1\(/);
      if (m) defined.add(m[2]);
    }
    for (let k = 0; k < declared.length; k++) {
      const fn = target.get(k);
      // a header's inline definition is not the function the library defines
      if (fn === undefined || defined.has(fn) || !declarations.has(fn)) continue;
      record(declared[k], declarations.get(fn));
    }
  }
  for (const file of sources) {
    const ir = compile(file, ['-S', '-emit-llvm', '-O0', '-Xclang', '-disable-llvm-passes', '-o', '-']);
    if (ir.status !== 0) throw new Error(`${file} does not compile:\n${ir.stderr.slice(0, 4000)}`);
    for (const line of ir.stdout.split('\n')) {
      const m = line.match(/^define (.*?)@("?)([^\s"(]+)\2\((.*)\)[^(){}]*\{$/);
      if (!m || /\b(internal|private|available_externally|linkonce|linkonce_odr)\b/.test(m[1])) continue;
      record(m[3], irType(m[1], m[4].replace(/ %[\w.]+/g, '')));
    }
  }
} finally {
  rmSync(dir, { recursive: true, force: true });
}
const out = names.filter(n => found.has(n) && !conflicting.has(n)).map(n => `${n} ${found.get(n)}`);
process.stdout.write(out.join('\n') + (out.length ? '\n' : ''));
