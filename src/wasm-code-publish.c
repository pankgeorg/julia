#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"
#include "julia_internal.h"
#include "wasm-code-publish.h"

// Publication, as the native JIT's (jitlayers.cpp, jl_publish_compiled_ci): whoever
// sets specptr from null owns the CodeInstance's entry; the specialized flag is set
// before invoke is released, and invoke matching specptr is flagged last, so a reader
// that sees both pointers (jl_read_codeinst_invoke) sees a complete entry.
void jl_wasm_publish(jl_code_instance_t *ci, uintptr_t specptr, uintptr_t wrapper,
                     jl_invoke_api_t api) JL_NOTSAFEPOINT
{
    void *prev = NULL;
    void *spec = (void*)specptr;
    jl_callptr_t invoke = api == JL_INVOKE_SPECSIG ? (jl_callptr_t)wrapper
                                                   : jl_invoke_api_callptr(api);
    int owner = jl_atomic_cmpswap_acqrel(&ci->specptr.fptr, &prev, spec);
    assert(owner && "publication was checked before installation was kept");
    (void)owner;
    if (api == JL_INVOKE_SPECSIG)
        jl_atomic_fetch_or_relaxed(&ci->flags, JL_CI_FLAGS_SPECPTR_SPECIALIZED);
    jl_atomic_store_release(&ci->invoke, invoke);
    jl_atomic_fetch_or_relaxed(&ci->flags, JL_CI_FLAGS_INVOKE_MATCHES_SPECPTR);
}

// A fallback can cover worlds on both sides of the published code. Keep its
// range intact and let dispatch skip the compiled entry outside its worlds.
void jl_wasm_end_shadowing(jl_code_instance_t *ci)
{
    jl_method_instance_t *mi = jl_get_ci_mi(ci);
    if (!jl_is_method(mi->def.method))
        return;
    if (jl_mi_cache_has_ci(mi, ci))
        jl_mi_cache_insert(mi, ci);
    jl_method_instance_t *unspec = jl_atomic_load_relaxed(&mi->def.method->unspecialized);
    if (unspec == NULL || unspec == mi)
        return;
    jl_array_t *pairs = jl_alloc_vec_any(2);
    JL_GC_PUSH1(&pairs);
    jl_array_ptr_set(pairs, 0, (jl_value_t*)unspec);
    jl_array_ptr_set(pairs, 1, mi->specTypes);
    jl_method_table_invalidate_deferred(pairs, 0);
    JL_GC_POP();
}
#endif
