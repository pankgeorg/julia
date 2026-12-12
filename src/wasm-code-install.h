#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_WASM_CODE_INSTALL_H
#define JL_WASM_CODE_INSTALL_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    JL_WASM_INSTALL_VERSION = 1, JL_WASM_SLOT_LIMIT = 65536,
    JL_WASM_CHUNK_LIMIT = 1024 * 1024, JL_WASM_INSTALL_HEADER = 48,
    JL_WASM_INSTALL_BINDINGS_MAX = (JL_WASM_CHUNK_LIMIT - JL_WASM_INSTALL_HEADER) / 16
};

#define JL_WASM_INSTALL_WIRE_BYTES(count) (JL_WASM_INSTALL_HEADER + (size_t)(count) * 16)

typedef enum {
    JL_WASM_INSTALL_OK, JL_WASM_INSTALL_UNAVAILABLE, JL_WASM_INSTALL_BAD_OBJECT,
    JL_WASM_INSTALL_WIDTH, JL_WASM_INSTALL_LIMIT, JL_WASM_INSTALL_RELOCATION,
    JL_WASM_INSTALL_UNRESOLVED, JL_WASM_INSTALL_SIGNATURE, JL_WASM_INSTALL_TABLE_FULL,
    JL_WASM_INSTALL_COMPILE, JL_WASM_INSTALL_INSTANTIATE, JL_WASM_INSTALL_PROTOCOL,
    JL_WASM_INSTALL_OOM
} jl_wasm_install_status_t;

typedef struct {
    uint32_t kind, reserved;
    uint64_t slot;
} jl_wasm_binding_t;

typedef struct {
    uint64_t compile_ns, instantiate_ns;
} jl_wasm_install_reply_t;

typedef struct {
    uintptr_t first;
    uint32_t count;
} jl_wasm_reservation_t;

int jl_wasm_install_busy(void);
int jl_wasm_install_begin(void);
void jl_wasm_install_end(void);
uintptr_t jl_wasm_jit_table_size(void);
uint32_t jl_wasm_slots_charged(void);
uint32_t jl_wasm_slots_retired(void);
jl_wasm_install_status_t jl_wasm_install_probe(void);
jl_wasm_install_status_t jl_wasm_reserve(jl_wasm_reservation_t *r, uintptr_t first, uint32_t count);
void jl_wasm_retire(jl_wasm_reservation_t *r);
// `wire` holds JL_WASM_INSTALL_WIRE_BYTES(count) bytes: the header, written here without
// allocating, followed by the caller's `count` bindings.
jl_wasm_install_status_t jl_wasm_install_code(const jl_wasm_reservation_t *r,
    const void *module, size_t size, void *wire, size_t count, jl_wasm_install_reply_t *reply);

#ifdef __cplusplus
}
#endif
#endif
#endif
