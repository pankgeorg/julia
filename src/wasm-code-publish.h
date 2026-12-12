#ifdef _OS_WASI_
// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_WASM_CODE_PUBLISH_H
#define JL_WASM_CODE_PUBLISH_H

#ifdef __cplusplus
extern "C" {
#endif

void jl_wasm_publish(jl_code_instance_t *ci, uintptr_t specptr, uintptr_t wrapper,
                     jl_invoke_api_t api) JL_NOTSAFEPOINT;
void jl_wasm_end_shadowing(jl_code_instance_t *ci) JL_CANSAFEPOINT;
void jl_wasm_register_engine_step(size_t step, size_t step_out) JL_NOTSAFEPOINT;
int jl_wasm_engine_step_fits(size_t step, size_t step_out) JL_NOTSAFEPOINT;

#ifdef __cplusplus
}
#endif
#endif
#endif
