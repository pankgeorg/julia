/* This file is a part of Julia. License is MIT: https://julialang.org/license */
#ifndef LBT_WASI_FORWARDS_H
#define LBT_WASI_FORWARDS_H
#include <stddef.h>
#include <stdint.h>

/* An exported function, by its index in libblastrampoline's EXPORTED_FUNCS. */
typedef struct {
    int32_t index;
    const void *address;
} lbt_wasi_forward_t;

extern const lbt_wasi_forward_t lbt_wasi_forwards[];
extern const size_t lbt_wasi_nforwards;

#endif
