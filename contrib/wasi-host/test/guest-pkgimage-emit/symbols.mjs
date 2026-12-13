// This file is a part of Julia. License is MIT: https://julialang.org/license

import { helper } from '../../pkgimage-emit.mjs';

export function symbols(bits) {
  const word = bits === 64 ? 'j' : 'i';
  return [
    helper('__multi3', 'v' + word + 'jjjj'), helper('ijl_box_int' + bits, word + word),
    helper('ijl_get_pgcstack', word), helper('ijl_invoke', word.repeat(3) + 'i' + word),
    helper('jl_wasm_safepoint_poll', 'v' + word), helper('jl_wasm_stack_check', 'v'),
  ];
}
