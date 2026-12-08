// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';

const [lean, compiler] = process.argv.slice(2).map(path => new WebAssembly.Module(readFileSync(path)));
const imports = module => WebAssembly.Module.imports(module).map(({module, name}) => `${module}.${name}`).sort();
const custom = module => imports(module).filter(name => !name.startsWith('wasi_snapshot_preview1.'));
const expected = ['io', 'task_switch', 'wait', 'wake'].map(name => `julia_host.${name}`);
assert.deepEqual(custom(lean), expected);
assert.deepEqual(custom(compiler), expected);
const decoder = new TextDecoder();
const names = module => decoder.decode(WebAssembly.Module.customSections(module, 'name')[0]);
assert.ok(names(lean).length > 0, "missing lean name section");
assert.doesNotMatch(names(lean), /LLVMInitializeWebAssembly|jl_wasm_compile_method|_ZN4llvm/);
assert.match(names(compiler), /LLVMInitializeWebAssembly/);
assert.match(names(compiler), /jl_wasm_compile_method/);
console.log('lean command has no compiler names and both profiles retain the four host imports');
