#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_WASM_PKGIMAGE_EMIT_H
#define JL_WASM_PKGIMAGE_EMIT_H

#include "wasm-jit-template.h"
#include "wasm-pkgimage.h"

namespace jl_wasm_jit {

struct Capture {
    jl_wasm_pkg_t *pkg;
    jl_wasm_pkg_key_t key;
    Template recipe;
    uint64_t step = 0, step_out = 0;
    const char *reason = "UNSUPPORTED";
};

const char *check_source(jl_code_instance_t *ci, jl_code_info_t *src, size_t world);
uint32_t package_edge(jl_code_instance_t *ci, jl_code_instance_t *target, size_t world);
bool package_root(Capture &capture, jl_code_instance_t *ci, jl_value_t *v, llvm::StringRef name, size_t world);
Status emit_package(Capture &capture, jl_code_instance_t *ci, size_t world);

}
#endif
#endif
