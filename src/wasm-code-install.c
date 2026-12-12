#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "support/platform.h"
#include "wasm-host.h"
#include "wasm-code-install.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#ifdef _P64
#define JL_WASM_TABLE_WORD "i64"
#else
#define JL_WASM_TABLE_WORD "i32"
#endif

extern uintptr_t jl_wasm_jit_grow_table(uintptr_t);
extern void jl_wasm_jit_clear_slots(uintptr_t, uintptr_t);

__asm__(
    ".text\n"
    ".tabletype __indirect_function_table, funcref\n"
    ".globl jl_wasm_jit_table_size\n"
    "jl_wasm_jit_table_size:\n"
    ".functype jl_wasm_jit_table_size () -> (" JL_WASM_TABLE_WORD ")\n"
    "table.size __indirect_function_table\n"
    "end_function\n"
    ".globl jl_wasm_jit_grow_table\n"
    "jl_wasm_jit_grow_table:\n"
    ".functype jl_wasm_jit_grow_table (" JL_WASM_TABLE_WORD ") -> (" JL_WASM_TABLE_WORD ")\n"
    "ref.null_func\n"
    "local.get 0\n"
    "table.grow __indirect_function_table\n"
    "end_function\n"
    ".globl jl_wasm_jit_clear_slots\n"
    "jl_wasm_jit_clear_slots:\n"
    ".functype jl_wasm_jit_clear_slots (" JL_WASM_TABLE_WORD ", " JL_WASM_TABLE_WORD ") -> ()\n"
    "local.get 0\n"
    "ref.null_func\n"
    "local.get 1\n"
    "table.fill __indirect_function_table\n"
    "end_function\n"
);
#undef JL_WASM_TABLE_WORD

typedef struct {
    uint32_t version, op, width, slots;
    uint64_t first, module, bytes;
    uint32_t bindings, reserved;
} request_t;

_Static_assert(sizeof(request_t) == JL_WASM_INSTALL_HEADER && offsetof(request_t, bindings) == 40 &&
               sizeof(jl_wasm_binding_t) == 16 && sizeof(jl_wasm_install_reply_t) == 16, "io(41) ABI");

JL_WASM_HOST_IMPORT("io")
int32_t jl_wasm_jit_io(uint32_t, const void *, size_t, void *, size_t, uint64_t);

static uint32_t charged, retired;
static int busy;

int jl_wasm_install_busy(void) { return busy; }
int jl_wasm_install_begin(void)
{
    if (busy)
        return 0;
    busy = 1;
    return 1;
}
void jl_wasm_install_end(void) { busy = 0; }

uint32_t jl_wasm_slots_charged(void) { return charged; }
uint32_t jl_wasm_slots_retired(void) { return retired; }

jl_wasm_install_status_t jl_wasm_reserve(jl_wasm_reservation_t *r, uintptr_t first, uint32_t count)
{
    if (count > JL_WASM_SLOT_LIMIT - charged || count > UINTPTR_MAX - first)
        return JL_WASM_INSTALL_TABLE_FULL;
    uintptr_t actual = jl_wasm_jit_grow_table(count);
    if (actual == UINTPTR_MAX)
        return JL_WASM_INSTALL_TABLE_FULL;
    charged += count;
    r->first = actual;
    r->count = count;
    return actual == first ? JL_WASM_INSTALL_OK : JL_WASM_INSTALL_PROTOCOL;
}

void jl_wasm_retire(jl_wasm_reservation_t *r)
{
    if (r->count) {
        jl_wasm_jit_clear_slots(r->first, r->count);
        retired += r->count;
        r->count = 0;
    }
}

static jl_wasm_install_status_t transact(request_t *req, size_t bytes, jl_wasm_install_reply_t *reply)
{
    int32_t result = jl_wasm_jit_io(41, req, bytes, reply, sizeof(*reply), 0);
    if (result == -ENOSYS)
        return JL_WASM_INSTALL_UNAVAILABLE;
    if (result < 0 || result > JL_WASM_INSTALL_PROTOCOL)
        return JL_WASM_INSTALL_PROTOCOL;
    return (jl_wasm_install_status_t)result;
}

jl_wasm_install_status_t jl_wasm_install_probe(void)
{
    request_t req = {JL_WASM_INSTALL_VERSION, 0, 8 * sizeof(uintptr_t)};
    jl_wasm_install_reply_t reply;
    return transact(&req, sizeof(req), &reply);
}

jl_wasm_install_status_t jl_wasm_install_code(const jl_wasm_reservation_t *r,
    const void *module, size_t size, const jl_wasm_binding_t *bindings, size_t count,
    jl_wasm_install_reply_t *reply)
{
    if (size > JL_WASM_CHUNK_LIMIT || count > (JL_WASM_CHUNK_LIMIT - sizeof(request_t)) / sizeof(*bindings))
        return JL_WASM_INSTALL_LIMIT;
    size_t bytes = sizeof(request_t) + count * sizeof(*bindings);
    request_t *req = (request_t*)malloc(bytes);
    if (!req)
        return JL_WASM_INSTALL_OOM;
    *req = (request_t){JL_WASM_INSTALL_VERSION, 1, 8 * sizeof(uintptr_t), r->count,
                       r->first, (uintptr_t)module, size, count, 0};
    if (count)
        memcpy(req + 1, bindings, count * sizeof(*bindings));
    jl_wasm_install_status_t status = transact(req, bytes, reply);
    free(req);
    return status;
}
#endif
