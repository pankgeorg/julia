#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_WASM_JIT_H
#define JL_WASM_JIT_H

#include "wasm-jit-link.h"

namespace jl_wasm_jit {

struct Entry {
    jl_code_instance_t *ci = nullptr;
    uintptr_t invoke = 0;
    uintptr_t specptr = 0;
    jl_invoke_api_t api = JL_INVOKE_ARGS;
};

struct CompileStats {
    uint64_t inference_ns = 0;
    uint64_t ir_ns = 0;
    uint64_t passes_ns = 0;
    uint64_t emission_ns = 0;
    LinkStats link;
};

const Entry *lookup(jl_code_instance_t *ci, size_t world) JL_NOTSAFEPOINT;
extern "C" Status jl_wasm_compile_method(jl_method_instance_t *mi, size_t world,
                                        Entry *entry, CompileStats *stats) JL_CANSAFEPOINT;

}
#endif

#endif
