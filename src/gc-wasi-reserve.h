// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_GC_WASI_RESERVE_H
#define JL_GC_WASI_RESERVE_H

#ifdef _OS_WASI_
#include <stddef.h>

int jl_gc_wasi_reserve_enable(int enabled);
void *jl_gc_wasi_malloc(size_t size);
void *jl_gc_wasi_realloc(void *ptr, size_t old_size, size_t size);
void jl_gc_wasi_free(void *ptr);

#endif

#endif
