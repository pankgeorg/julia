// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "support/platform.h"
#include "wasm-host.h"
#include "wasm-pkgimage-reader.h"
#include <string.h>

static jl_pi_pair_t pair;
static uint8_t bytes[2][4096];
static uintptr_t data[32 / sizeof(uintptr_t)];
static jl_pi_chunk_t chunks[2];

static uintptr_t identity(uintptr_t x) { return x; }

JL_WASM_HOST_EXPORT("pair") void *get_pair(void) { return &pair; }
JL_WASM_HOST_EXPORT("bytes") uint8_t *get_bytes(unsigned i) { return bytes[i]; }
JL_WASM_HOST_EXPORT("charged") uint32_t charged(void) { return jl_wasm_slots_charged(); }
JL_WASM_HOST_EXPORT("retired") uint32_t retired(void) { return jl_wasm_slots_retired(); }
JL_WASM_HOST_EXPORT("busy") int busy(void) { return jl_wasm_install_busy(); }
JL_WASM_HOST_EXPORT("base") void *base(unsigned i) { return chunks[i].data; }
JL_WASM_HOST_EXPORT("cell") void *cell(unsigned i, unsigned j)
{
    return j ? &chunks[i].roots[j].value : &chunks[i].entries[0].ci;
}
JL_WASM_HOST_EXPORT("symbol") uintptr_t symbol(unsigned i) { return i ? (uintptr_t)identity : (uintptr_t)data; }
JL_WASM_HOST_EXPORT("scratch") void *scratch(unsigned i) { return chunks[i].module; }

static int entry_abi(const char *spec, const char *invoke)
{
    return !strcmp(spec, sizeof(void*) == 8 ? "jjjj" : "iiii") &&
           !strcmp(invoke, sizeof(void*) == 8 ? "jjjij" : "iiiii");
}

JL_WASM_HOST_EXPORT("prepare") int prepare(unsigned i, uint32_t size, uintptr_t first)
{
    jl_pi_binding_t bindings[] = {
        {NULL, (uintptr_t)data, sizeof(data), sizeof(uintptr_t)},
        {sizeof(uintptr_t) == 8 ? "jj" : "ii", (uintptr_t)identity}
    };
    jl_pi_map_t map = {bindings, 2, 0, entry_abi};
    jl_pi_chunk_t *c = &chunks[i];
    jl_pi_release(c, 0);
    memset(c, 0, sizeof(*c));
    if (size > sizeof(bytes[i]))
        return JL_PI_LENGTH;
    jl_pi_reason_t status = jl_pi_prepare(c, bytes[i], size, &pair, i, &map, first);
    if (!status)
        c->entries[0].ci = (void*)(uintptr_t)c->entries[0].ordinal;
    return status;
}

JL_WASM_HOST_EXPORT("install") int install(void)
{
    if (!jl_wasm_install_begin())
        return JL_PI_BUSY;
    jl_pi_reason_t status = jl_pi_status(jl_wasm_install_probe());
    for (unsigned i = 0; i < 2 && !status; i++)
        status = jl_pi_stage(chunks + i);
    for (unsigned i = 0; i < 2; i++) {
        jl_pi_release(chunks + i, !status);
        memset(chunks + i, 0, sizeof(*chunks));
    }
    jl_wasm_install_end();
    return status;
}

JL_WASM_HOST_EXPORT("exhaust") int exhaust(void)
{
    jl_wasm_reservation_t r = {0};
    uint32_t left = JL_WASM_SLOT_LIMIT - charged();
    if (jl_wasm_reserve(&r, jl_wasm_jit_table_size(), left))
        return 0;
    jl_wasm_retire(&r);
    return jl_wasm_reserve(&r, jl_wasm_jit_table_size(), 1) == JL_WASM_INSTALL_TABLE_FULL;
}
