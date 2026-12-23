// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"
#include "julia_internal.h"

#include <stdio.h>

#define PRINT(name, value) printf("%s %zu\n", #name, (size_t)(value))

int main(void)
{
    PRINT(word, sizeof(void*));
    PRINT(pointer_align, _Alignof(void*));
    PRINT(task_gcstack, offsetof(jl_task_t, gcstack));
    PRINT(task_ptls, offsetof(jl_task_t, ptls));
    PRINT(tls_safepoint, offsetof(jl_tls_states_t, safepoint));
    PRINT(tls_state, offsetof(jl_tls_states_t, gc_state));
    PRINT(tls_state_align, _Alignof(_Atomic(int8_t)));
    PRINT(tls_state_safe, JL_GC_STATE_SAFE);
    PRINT(tls_state_unsafe, JL_GC_STATE_UNSAFE);
    PRINT(memory_length, offsetof(jl_genericmemory_t, length));
    PRINT(memory_pointer, offsetof(jl_genericmemory_t, ptr));
    PRINT(memory_size, sizeof(jl_genericmemory_t));
    PRINT(memory_inline_offset, JL_GENERICMEMORY_INLINE_DATA_OFFSET);
    PRINT(max_pool_payload, GC_MAX_SZCLASS);
    PRINT(heap_align, JL_HEAP_ALIGNMENT);
    PRINT(tag_size, sizeof(jl_taggedvalue_t));
    PRINT(tag_header, offsetof(jl_taggedvalue_t, header));
    PRINT(old_marked, GC_OLD_MARKED);
    PRINT(perm_not_remset, GC_PERM_NOT_REMSET);
    PRINT(perm_or_marked, GC_PERM | GC_MARKED);
    PRINT(max_align, MAX_ALIGN);
    PRINT(primitive8_align, JL_PRIMITIVE_ALIGN(8));
    PRINT(primitive16_align, JL_PRIMITIVE_ALIGN(16));
    PRINT(probe_field_offset, JL_LAYOUT_PROBE_OFFSET);
    PRINT(probe_size, LLT_ALIGN(JL_LAYOUT_PROBE_OFFSET + 16, JL_PRIMITIVE_ALIGN(16)));
    PRINT(frame_size, sizeof(jl_gcframe_t));
    PRINT(frame_nroots, offsetof(jl_gcframe_t, nroots));
    PRINT(frame_prev, offsetof(jl_gcframe_t, prev));
    PRINT(frame_with_one_root, JL_GC_ENCODE_PUSHARGS(1));
    PRINT(pool_base, offsetof(jl_tls_states_t, gc_tls.heap.norm_pools));
    PRINT(pool_stride, sizeof(jl_gc_pool_t));
    unsigned previous = jl_gc_szclass(sizeof(jl_taggedvalue_t));
    for (unsigned payload = 0; payload <= GC_MAX_SZCLASS; ++payload) {
        unsigned next = payload == GC_MAX_SZCLASS ? UINT_MAX :
            jl_gc_szclass(payload + 1 + sizeof(jl_taggedvalue_t));
        if (previous != next) {
            printf("pool %u %d %zu\n", payload, jl_gc_sizeclasses[previous],
                   offsetof(jl_tls_states_t, gc_tls.heap.norm_pools) + previous * sizeof(jl_gc_pool_t));
            previous = next;
        }
    }
    return 0;
}
