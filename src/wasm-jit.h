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
    uint64_t first_emission_ns = 0; // the first of the frame-sizing compiles
    unsigned emission_rounds = 0;
    uint64_t engine_step = 0;
    uint64_t engine_step_out = 0;
    uint64_t max_values = 0;        // most lowered values of a function, before the locals bound
    uint64_t max_locals = 0;        // most locals of an emitted function, parameters included
    uint64_t demoted_loads = 0;     // loads of values the locals bound keeps in the frame
    uint64_t code_bytes = 0;        // the function bodies of the emitted object
    unsigned direct_calls = 0;      // calls bound to code this compiler installed
    unsigned image_calls = 0;       // calls bound to entries the image published
    unsigned trampolines = 0;       // calls made through jl_invoke
    bool task_stack = false;        // the task's stack ran out (StackOverflowError) before code generation
    LinkStats link;
};

const Entry *lookup(jl_code_instance_t *ci, size_t world) JL_NOTSAFEPOINT;
// A request is running: from its capability probe until its entry is published or rolled back.
bool compiler_busy() JL_NOTSAFEPOINT;
extern "C" Status jl_wasm_compile_method(jl_method_instance_t *mi, size_t world,
                                        Entry *entry, CompileStats *stats) JL_CANSAFEPOINT;

}
#endif

#endif
