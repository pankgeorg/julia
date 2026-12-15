#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_WASM_PKGIMAGE_READER_H
#define JL_WASM_PKGIMAGE_READER_H

#include "wasm-code-install.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    JL_PI_OK, JL_PI_MAGIC, JL_PI_VERSION, JL_PI_TYPE, JL_PI_FLAGS, JL_PI_WIDTH,
    JL_PI_RANGE, JL_PI_LIMIT, JL_PI_LENGTH, JL_PI_ORDER, JL_PI_DUPLICATE,
    JL_PI_RUNTIME, JL_PI_REQUEST, JL_PI_HASH, JL_PI_JI, JL_PI_PROVIDER,
    JL_PI_IDENTITY, JL_PI_WASM, JL_PI_SIGNATURE, JL_PI_UNRESOLVED,
    JL_PI_FIXUP, JL_PI_OVERLAP, JL_PI_OVERFLOW, JL_PI_ROOT,
    JL_PI_UNAVAILABLE, JL_PI_BUSY, JL_PI_TABLE_FULL, JL_PI_STACK, JL_PI_COMPILE,
    JL_PI_INSTANTIATE, JL_PI_PROTOCOL, JL_PI_OUT_OF_MEMORY, JL_PI_WORLD,
    JL_PI_NO_IR, JL_PI_OWNER, JL_PI_EDGE, JL_PI_REINFERRED, JL_PI_REASONS
} jl_pi_reason_t;

typedef struct {
    uint8_t runtime[32], request[32], ji[32];
} jl_pi_pair_t;

typedef struct {
    const char *signature;
    uintptr_t address;
    uint32_t size, align;
} jl_pi_binding_t;

typedef struct {
    const jl_pi_binding_t *symbols;
    uint32_t count;
    int sjlj;
    int (*entry_abi)(const char *spec, const char *invoke);
} jl_pi_map_t;

typedef struct {
    uint32_t ordinal;
    uint8_t witness[32];
    uintptr_t spec, invoke;
    void *ci;
} jl_pi_entry_t;

typedef struct {
    uint32_t kind, index;
    void *value;
} jl_pi_root_t;

typedef struct {
    uintptr_t first;
    uint32_t slots, step, step_out, nentries, nroots, nbindings, bytes;
    jl_pi_entry_t *entries;
    jl_pi_root_t *roots;
    jl_wasm_binding_t *bindings;
    uint8_t *module, *data, *wire;
    jl_wasm_reservation_t reservation;
} jl_pi_chunk_t;

// The caller passes a zeroed chunk and releases it even on a preparation error.
jl_pi_reason_t jl_pi_prepare(jl_pi_chunk_t *chunk, const uint8_t *bytes, size_t length,
                             const jl_pi_pair_t *pair, uint32_t ordinal, const jl_pi_map_t *map,
                             uintptr_t first);
jl_pi_reason_t jl_pi_stage(jl_pi_chunk_t *chunk);
void jl_pi_release(jl_pi_chunk_t *chunk, int committed);
jl_pi_reason_t jl_pi_status(jl_wasm_install_status_t status);

#ifdef __cplusplus
}
#endif
#endif
#endif
