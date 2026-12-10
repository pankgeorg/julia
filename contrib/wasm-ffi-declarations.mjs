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
// Prints "name type mask" for every name found, the type written as the
// runtime reads it: the letter of the result ('v' none, 'i' i32, 'j' i64,
// 'f' f32, 'd' f64), the letters of the parameters, and for a variadic function
// '.' after the fixed ones, standing for the pointer the variable arguments are
// passed through. The mask has one letter per slot: 'i' for a proven C integer
// in an i32 or i64 slot, 'p' for an LLVM pointer, and '-' otherwise.
// A name is left out, its declaration not known, when nothing declares
// it, when a header only defines a private inline copy, when a parameter has no wasm value type,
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
const debugFlags = ['-g', '-fstandalone-debug'];

// ABI lowering can coerce a record to an LLVM integer. Debug types retain
// the source declaration for both a definition and a typed function pointer.
function debugTypes(ir) {
  const nodes = new Map([...ir.matchAll(/^(!\d+) = (?:distinct )?(.*)$/gm)].map(([, id, node]) => [id, node]));
  const field = (id, name) => nodes.get(id)?.match(new RegExp(`(?:\\(|, )${name}: (!\\d+)[,)]`))?.[1];
  function isInteger(id) {
    let node = nodes.get(id);
    while (node?.startsWith('!DIDerivedType(') &&
           /^!DIDerivedType\(tag: DW_TAG_(?:typedef|const_type|volatile_type|restrict_type|atomic_type),/.test(node)) {
      id = field(id, 'baseType');
      node = nodes.get(id);
    }
    return /^!DIBasicType\(.*encoding: DW_ATE_(?:boolean|signed(?:_char)?|unsigned(?:_char)?)[,)]/.test(node ?? '') ||
           node?.startsWith('!DICompositeType(tag: DW_TAG_enumeration_type,');
  }
  function kinds(type) {
    const list = nodes.get(field(type, 'types'))?.match(/^!\{(.*)\}$/)?.[1];
    return list?.split(', ').map(isInteger) ?? [];
  }
  return {
    function: id => kinds(field(id, 'type')),
    pointer: id => kinds(field(field(field(id, 'var'), 'type'), 'baseType')),
  };
}

function slotMask(ir, values, integer) {
  if (ir === 'ptr') return 'p';
  return integer && (values === 'i' || values === 'j') ? 'i' : '-'.repeat(values.length);
}

function irType(before, params, kinds) {
  const rtype = before.trim().split(/\s+/).filter(t => RESULT_TYPES.test(t)).pop();
  if (rtype === undefined) return null;
  const wide = rtype === 'i128' || rtype === 'fp128';
  let type = rtype === 'void' ? 'v' : wide ? 'v' + ptr : letters(rtype);
  let mask = wide ? '-p' : slotMask(rtype, type, kinds[0]);
  const args = split(params);
  const variadic = args.at(-1) === '...';
  if (variadic) args.pop();
  // The wasm C ABI has one IR parameter per nonempty fixed argument, plus
  // any explicit sret pointer. If arguments have disappeared, refuse widths.
  const sret = Number(/^ptr\b.*\bsret\(/.test(args[0] ?? ''));
  const aligned = args.length - sret === kinds.length - 1 - Number(variadic);
  for (const [k, p] of args.entries()) {
    const t = p.split(/\s+/)[0];
    const l = letters(t);
    if (l === null) return null;
    type += l;
    mask += slotMask(t, l, aligned && kinds[k + 1 - sret]);
  }
  return variadic ? [type + '.', mask + '-'] : [type, mask];
}

function externalDefinition(line) {
  const m = line.match(/^define (.*?)@("?)([^\s"(]+)\2\((.*)\)[^(){}]*\{$/);
  if (!m || /\b(internal|private|available_externally|linkonce|linkonce_odr)\b/.test(m[1])) return null;
  return [m[3], m[1], m[4]];
}

// A pointer wins over any other kind. An integer must be proven by every declaration.
const found = new Map(), conflicting = new Set();
function record(name, decl) {
  if (!wanted.has(name)) return;
  const old = found.get(name);
  if (decl === null || (old !== undefined && old[0] !== decl[0])) { conflicting.add(name); return; }
  const mask = old === undefined ? decl[1] : [...decl[1]].map((c, k) => {
    const previous = old[1][k];
    if (c === 'p' || previous === 'p') return 'p';
    return c === 'i' && previous === 'i' ? 'i' : '-';
  }).join('');
  found.set(name, [decl[0], mask]);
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
      list.map((n, k) => `__typeof__(&${n}) jl_ffi_decl_${k} = &${n};\n`).join(''));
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
    const ir = compile(source, ['-std=gnu2x', '-S', '-emit-llvm', '-O0', ...debugFlags, '-o', '-', ...depFlags]);
    if (ir.status !== 0) throw new Error(`the declarations do not compile:\n${ir.stderr.slice(0, 4000)}`);
    if (depfile) {
      // The generated translation unit vanishes after this scan.
      writeFileSync(depfile + '.tmp', readFileSync(deps, 'utf8').replace(source.replaceAll(' ', '\\ '), ''));
      renameSync(depfile + '.tmp', depfile);
    }
    const debug = debugTypes(ir.stdout);
    const target = new Map(), declarations = new Map();
    for (const line of ir.stdout.split('\n')) {
      let m = line.match(/^@jl_ffi_decl_(\d+) = .* global ptr @(?:"([^"]+)"|([^\s,]+)), .* !dbg (!\d+)$/);
      if (m) {
        target.set(Number(m[1]), [m[2] ?? m[3], debug.pointer(m[4])]);
        continue;
      }
      m = line.match(/^declare (.*?)@("?)([^\s"(]+)\2\((.*)\)[^)]*$/);
      if (m) declarations.set(m[3], [m[1], m[4]]);
      const def = externalDefinition(line);
      if (def) declarations.set(def[0], def.slice(1));
    }
    for (let k = 0; k < declared.length; k++) {
      const entry = target.get(k);
      if (entry === undefined || !declarations.has(entry[0])) continue;
      record(declared[k], irType(...declarations.get(entry[0]), entry[1]));
    }
  }
  for (const file of sources) {
    const ir = compile(file, ['-S', '-emit-llvm', '-O0', ...debugFlags, '-Xclang', '-disable-llvm-passes', '-o', '-']);
    if (ir.status !== 0) throw new Error(`${file} does not compile:\n${ir.stderr.slice(0, 4000)}`);
    const debug = debugTypes(ir.stdout);
    for (const line of ir.stdout.split('\n')) {
      const def = externalDefinition(line);
      if (def && wanted.has(def[0]))
        record(def[0], irType(def[1], def[2], debug.function(line.match(/ !dbg (!\d+)\b/)?.[1])));
    }
  }
} finally {
  rmSync(dir, { recursive: true, force: true });
}
const out = names.filter(n => found.has(n) && !conflicting.has(n)).map(n => `${n} ${found.get(n).join(' ')}`);
process.stdout.write(out.join('\n') + (out.length ? '\n' : ''));
