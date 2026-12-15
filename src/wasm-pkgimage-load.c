#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"
#include "julia_internal.h"
#include "wasm-host.h"
#include "wasm-pkgimage-install.h"

JL_WASM_HOST_IMPORT("io")
int32_t jl_wasm_pkg_io(uint32_t, const void *, size_t, void *, size_t, uint64_t);

enum { PKG_LOOKUP = 47, MAX_RECEIPT = 66 * 1024 * 1024 };

static const char *read_string(const uint8_t **cursor, const uint8_t *end)
{
    const uint8_t *start = *cursor;
    const uint8_t *nul = (const uint8_t*)memchr(start, 0, end - start);
    if (!nul)
        return NULL;
    *cursor = nul + 1;
    return (const char*)start;
}

static int unpack(jl_pi_receipt_t *r, const uint8_t *p, const uint8_t *end)
{
    // Fixed-width fields in the host projection are little-endian, including
    // the two separate words of each module identifier.
    if (end - p < 136 || p[0] != 1 || p[1] != sizeof(void*) * 8)
        return 0;
    r->code_flags = p[2];
    r->sjlj = p[3];
    r->nsymbols = p[4] | p[5] << 8;
    r->nchunks = p[6] | p[7] << 8;
    if (r->nsymbols > 8192 || !r->nchunks || r->nchunks > 256)
        return 0;
    memcpy(r->pair.runtime, p + 8, 32);
    memcpy(r->pair.request, p + 40, 32);
    memcpy(r->identity_abi, p + 72, 32);
    memcpy(&r->uuid, p + 104, 16);
    memcpy(&r->build, p + 120, 16);
    p += 136;
    jl_pi_symbol_t *symbols = (jl_pi_symbol_t*)calloc(r->nsymbols + 1, sizeof(*symbols));
    jl_pi_blob_t *chunks = (jl_pi_blob_t*)calloc(r->nchunks, sizeof(*chunks));
    r->symbols = symbols;
    r->chunks = chunks;
    if (!symbols || !chunks)
        return 0;
    for (uint32_t i = 0; i < r->nsymbols; i++) {
        const char *name = read_string(&p, end);
        const char *sig = read_string(&p, end);
        if (!name || !sig)
            return 0;
        symbols[i].name = name;
        symbols[i].signature = *sig ? sig : NULL;
    }
    for (uint32_t i = 0; i < r->nchunks; i++) {
        jl_pi_blob_t *chunk = chunks + i;
        if (end - p < 36)
            return 0;
        memcpy(&chunk->expected_length, p, 4);
        memcpy(chunk->sha256, p + 4, 32);
        p += 36;
        if (chunk->expected_length > (size_t)(end - p))
            return 0;
        chunk->length = chunk->expected_length;
        chunk->bytes = p;
        p += chunk->length;
    }
    return p == end;
}

static void release_receipt(jl_pi_receipt_t *r, uint8_t *bytes)
{
    free((void*)r->symbols);
    free((void*)r->chunks);
    free(bytes);
}

static void load_package(jl_wasm_pkg_t *pkg) JL_CANSAFEPOINT
{
    jl_pi_receipt_t r = {0};
    memcpy(r.pair.ji, jl_wasm_pkg_digest(pkg), 32);
    int32_t n = jl_wasm_pkg_io(PKG_LOOKUP, r.pair.ji, 32, NULL, 0, 0);
    if (n <= 0 || n > MAX_RECEIPT)
        return;
    uint8_t *bytes = (uint8_t*)malloc(n);
    if (!bytes)
        return;
    if (jl_wasm_pkg_io(PKG_LOOKUP, r.pair.ji, 32, bytes, n, 0) == n && unpack(&r, bytes, bytes + n)) {
        JL_TRY {
            jl_wasm_pkg_install(pkg, &r);
        }
        JL_CATCH {
            release_receipt(&r, bytes);
            jl_rethrow();
        }
    }
    release_receipt(&r, bytes);
}

JL_WASM_HOST_EXPORT("pkgimage_enable")
int jl_wasm_pkgimage_enable(void)
{
    if (jl_wasm_pkg_hook)
        return 0;
    jl_wasm_pkg_hook = load_package;
    return 1;
}
#endif
