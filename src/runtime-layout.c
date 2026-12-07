// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"

#if defined(_OS_WASI_) && !defined(WITH_THIRD_PARTY_HEAP)
#include "julia_internal.h"
#include "runtime-layout.h"

JL_HIDDEN void jl_check_runtime_layout(uint64_t expected)
{
    uint64_t hash = JL_RUNTIME_LAYOUT_HASH_INIT;
    hash = jl_hash_runtime_layout_word(hash, JL_RUNTIME_LAYOUT_VERSION);
    hash = jl_hash_runtime_layout_word(hash, sizeof(void*));
#define HASH_FIELD(name, value) hash = jl_hash_runtime_layout_word(hash, value);
    JL_RUNTIME_LAYOUT_FIELDS(HASH_FIELD, _Alignof(__typeof__(((jl_tls_states_t*)0)->gc_state)))
#undef HASH_FIELD
    for (unsigned payload = 0; payload <= GC_MAX_SZCLASS;) {
        int object_size;
        int offset = jl_gc_classify_pools(payload, &object_size);
        unsigned upper_bound = object_size - sizeof(jl_taggedvalue_t);
        hash = jl_hash_runtime_layout_word(hash, upper_bound);
        hash = jl_hash_runtime_layout_word(hash, object_size);
        hash = jl_hash_runtime_layout_word(hash, offset);
        payload = upper_bound + 1;
    }
    if (hash != expected) {
        fputs("Julia image runtime layout does not match the linked runtime\n", stderr);
        abort();
    }
}

#endif
