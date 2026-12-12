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

// After publication, the dispatch state that would still choose other code for the
// CodeInstance's signature in its worlds: cache entries that send it to the method's
// template, which are ended as adding code to the native JIT ends them
// (jl_add_codeinsts_to_jit), and interpreter entries of the same MethodInstance cached
// ahead of it, which are made invalid from its first world on. An interpreter entry
// runs the same method; ending it early changes nothing an older world sees.
void jl_wasm_end_shadowing(jl_code_instance_t *ci)
{
    jl_method_instance_t *mi = jl_get_ci_mi(ci);
    if (!jl_is_method(mi->def.method))
        return;
    size_t min_world = jl_atomic_load_relaxed(&ci->min_world);
    JL_LOCK(&world_counter_lock);
    for (jl_code_instance_t *other = jl_atomic_load_relaxed(&mi->cache); other && other != ci;
         other = jl_atomic_load_relaxed(&other->next)) {
        jl_value_t *inferred = jl_atomic_load_relaxed(&other->inferred);
        if (other->owner != jl_nothing || jl_atomic_load_relaxed(&other->invoke) != jl_fptr_interpret_call_addr ||
            (inferred && inferred != jl_nothing))
            continue;
        size_t other_min = jl_atomic_load_relaxed(&other->min_world);
        size_t end = min_world > other_min ? min_world - 1 : other_min - 1;
        if (jl_atomic_load_relaxed(&other->max_world) > end)
            jl_atomic_store_release(&other->max_world, end);
    }
    JL_UNLOCK(&world_counter_lock);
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
