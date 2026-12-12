// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_RUNTIME_LAYOUT_H
#define JL_RUNTIME_LAYOUT_H

#include <stdint.h>

#ifdef _CPU_WASM_
// GC frames and the tag word use the same word geometry as the default pointer.
static_assert(offsetof(jl_gcframe_t, nroots) == 0 &&
              offsetof(jl_gcframe_t, prev) == sizeof(void*) &&
              sizeof(jl_gcframe_t) == 2 * sizeof(void*));
static_assert(JL_GC_ENCODE_PUSHARGS(0) == 0 && JL_GC_ENCODE_PUSHARGS(1) == 4);
static_assert(offsetof(jl_taggedvalue_t, header) == 0 && sizeof(jl_taggedvalue_t) == sizeof(void*));
static_assert(GC_PERM_BITS == 15);
#endif

// The layout rules for Julia objects are probed with a struct of an 8-byte and a
// 16-byte primitive: the offset of its second field and its size.
#define JL_LAYOUT_PROBE_OFFSET LLT_ALIGN(8, JL_PRIMITIVE_ALIGN(16))

#define JL_RUNTIME_LAYOUT_VERSION 2
#define JL_RUNTIME_LAYOUT_FIELDS(X, gc_state_alignment) \
    X(taskGCStack, offsetof(jl_task_t, gcstack)) \
    X(taskPTLS, offsetof(jl_task_t, ptls)) \
    X(tlsSafepoint, offsetof(jl_tls_states_t, safepoint)) \
    X(tlsGCState, offsetof(jl_tls_states_t, gc_state)) \
    X(gcStateAlignment, gc_state_alignment) \
    X(gcStateSafe, JL_GC_STATE_SAFE) \
    X(gcStateUnsafe, JL_GC_STATE_UNSAFE) \
    X(memoryLength, offsetof(jl_genericmemory_t, length)) \
    X(memoryPointer, offsetof(jl_genericmemory_t, ptr)) \
    X(memorySize, sizeof(jl_genericmemory_t)) \
    X(memoryInlineOffset, JL_GENERICMEMORY_INLINE_DATA_OFFSET) \
    X(maxPoolPayload, GC_MAX_SZCLASS) \
    X(heapAlignment, JL_HEAP_ALIGNMENT) \
    X(tagSize, sizeof(jl_taggedvalue_t)) \
    X(oldMarked, GC_OLD_MARKED) \
    X(permNotRemset, GC_PERM_NOT_REMSET) \
    X(permOrMarked, GC_PERM | GC_MARKED) \
    X(maxAlign, MAX_ALIGN) \
    X(primitive8Align, JL_PRIMITIVE_ALIGN(8)) \
    X(primitive16Align, JL_PRIMITIVE_ALIGN(16)) \
    X(probeFieldOffset, JL_LAYOUT_PROBE_OFFSET) \
    X(probeSize, LLT_ALIGN(JL_LAYOUT_PROBE_OFFSET + 16, JL_PRIMITIVE_ALIGN(16)))

#define JL_RUNTIME_LAYOUT_HASH_INIT UINT64_C(14695981039346656037)

// FNV-1a over the little-endian encoding of the layout words.
static inline uint64_t jl_hash_runtime_layout_word(uint64_t hash, uint32_t word) JL_NOTSAFEPOINT
{
    for (unsigned i = 0; i < 4; ++i) {
        hash = (hash ^ (word & 0xff)) * UINT64_C(1099511628211);
        word >>= 8;
    }
    return hash;
}

#endif
