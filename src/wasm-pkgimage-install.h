#ifdef _OS_WASI_
// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_WASM_PKGIMAGE_INSTALL_H
#define JL_WASM_PKGIMAGE_INSTALL_H

#include "wasm-pkgimage.h"
#include "wasm-pkgimage-reader.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const uint8_t *bytes;
    size_t length;
    uint32_t expected_length;
    uint8_t sha256[32];
} jl_pi_blob_t;

typedef struct {
    const char *name;
    const char *signature; // NULL for data
} jl_pi_symbol_t;

// Immutable projection of a verified runtime, request and manifest. The caller
// authenticates the boot bytes, full profile and dependency closure before restore.
typedef struct {
    jl_pi_pair_t pair;
    uint8_t identity_abi[32];
    jl_uuid_t uuid, build;
    uint8_t code_flags, sjlj;
    uint32_t nsymbols, nchunks;
    const jl_pi_symbol_t *symbols;
    const jl_pi_blob_t *chunks;
} jl_pi_receipt_t;

typedef struct {
    uint64_t reasons[JL_PI_REASONS];
    uint32_t published, slots, retired;
} jl_pi_stats_t;

extern jl_pi_stats_t jl_wasm_pkg_stats;
jl_pi_reason_t jl_wasm_pkg_install(jl_wasm_pkg_t *pkg, const jl_pi_receipt_t *receipt) JL_CANSAFEPOINT;

#ifdef __cplusplus
}
#endif
#endif
#endif
