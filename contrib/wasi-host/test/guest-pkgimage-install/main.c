// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"
#include "julia_internal.h"
#include "static_exports.h"
#include "wasm-host.h"
#include "wasm-pkgimage-install.h"
#include "wasm-code-publish.h"
#include <openssl/sha.h>

extern void jl_wasm_set_engine_stack(size_t bytes);
extern int jl_repl_entrypoint(int argc, char **argv);
#define CHECK(test) do { if (!(test)) { fprintf(stderr, "failed: %s\n", #test); abort(); } } while (0)

static jl_pi_receipt_t receipt;
static jl_pi_blob_t blobs[2];
static uint8_t bytes[2][4096];
static jl_pi_symbol_t symbols[] = {{"ijl_box_int64", "jj"}, {"ijl_get_pgcstack", "j"}};
static jl_wasm_pkg_t *active;
static jl_code_instance_t *targets[2];
static uint8_t flags[2];

JL_WASM_HOST_EXPORT("pi_input") void *input(unsigned i, unsigned length)
{
    if (i == 2) return &receipt.pair;
    if (i == 3) return receipt.identity_abi;
    if (i == 4) return &receipt.uuid;
    if (i == 5) return &receipt.build;
    if (i == 6) return &receipt.code_flags;
    if (i == 7 || i == 8) return blobs[i - 7].sha256;
    CHECK(i < 2 && length <= sizeof(bytes[i]));
    blobs[i].bytes = bytes[i];
    blobs[i].length = blobs[i].expected_length = length;
    return bytes[i];
}

static unsigned reentries, competing;
static size_t redefined;

static void unchanged(void)
{
    for (unsigned i = 0; i < 2 - competing; i++) {
        jl_code_instance_t *ci = targets[i];
        CHECK(!jl_atomic_load_relaxed(&ci->invoke) && !jl_atomic_load_relaxed(&ci->specptr.fptr));
        CHECK(flags[i] == jl_atomic_load_relaxed(&ci->flags));
    }
}

JL_WASM_HOST_EXPORT("pi_reenter") int reenter(void)
{
    if (!active) {
        CHECK(jl_wasm_install_busy());
        return 0;
    }
    unchanged();
    CHECK(jl_wasm_pkg_install(active, &receipt) == JL_PI_BUSY);
    // A publisher that bypassed the installer guard takes the second entry while
    // the second chunk is being instantiated.
    if (++reentries == 2 && !strcmp(getenv("PI_MODE"), "compete")) {
        jl_wasm_publish(targets[1], 0, 0, JL_INVOKE_INTERPRETED);
        competing = 1;
    }
    // A real method replacement advances the world while the second chunk is being instantiated.
    if (reentries == 2 && !strcmp(getenv("PI_MODE"), "redefine")) {
        size_t world = jl_get_world_counter();
        JL_TRY {
            jl_value_t *ex = jl_eval_string(":(@noinline f(x::Int) = x + 1)");
            CHECK(ex);
            jl_toplevel_eval_in(jl_wasm_pkg_module(active), ex);
        }
        JL_CATCH {
            CHECK(0);
        }
        redefined = jl_get_world_counter();
        CHECK(redefined > world);
    }
    return 1;
}

JL_WASM_HOST_EXPORT("pi_charged") uint32_t charged(void) { return jl_wasm_slots_charged(); }
JL_WASM_HOST_EXPORT("pi_retired") uint32_t retired(void) { return jl_wasm_slots_retired(); }

static void reject(jl_pi_reason_t expected)
{
    uintptr_t before = jl_wasm_jit_table_size();
    jl_pi_reason_t reason = jl_wasm_pkg_install(active, &receipt);
    if (reason != expected)
        fprintf(stderr, "got %d expected %d\n", reason, expected);
    CHECK(reason == expected && jl_wasm_jit_table_size() == before && !jl_wasm_install_busy());
    unchanged();
}

static void mutate(unsigned offset, jl_pi_reason_t expected)
{
    uint8_t hash[32];
    memcpy(hash, blobs[1].sha256, 32);
    CHECK(offset < blobs[1].length);
    bytes[1][offset] ^= 1;
    CHECK(SHA256(bytes[1], blobs[1].length, blobs[1].sha256));
    reject(expected);
    bytes[1][offset] ^= 1;
    memcpy(blobs[1].sha256, hash, 32);
}

static void inspect(jl_wasm_pkg_t *pkg)
{
    if (strcmp(jl_symbol_name(jl_wasm_pkg_module(pkg)->name), "PIProbe"))
        return;
    const char *mode = getenv("PI_MODE");
    unsigned found = 0;
    for (unsigned i = 1; i <= jl_wasm_pkg_count(pkg); i++) {
        jl_wasm_pkg_key_t key;
        if (jl_wasm_pkg_describe(pkg, i, &key))
            continue;
        jl_code_instance_t *ci;
        CHECK(found < 2 && !jl_wasm_pkg_lookup(pkg, &key, &ci));
        targets[found] = ci;
        flags[found++] = jl_atomic_load_relaxed(&ci->flags);
        printf("key %s %u %u ", jl_symbol_name(jl_get_ci_mi(ci)->def.method->name), i, jl_cache_flags());
        for (unsigned j = 0; j < 32; j++)
            printf("%02x", key.witness[j]);
        puts("");
    }
    CHECK(found == 2);
    unchanged();
    if (!strcmp(mode, "save"))
        return;
    active = pkg;
    receipt.nchunks = 2;
    receipt.chunks = blobs;
    receipt.nsymbols = 2;
    receipt.symbols = symbols;
    receipt.sjlj = 1;
    uintptr_t first = jl_wasm_jit_table_size();
    uint32_t before = charged();
    receipt.identity_abi[0] ^= 1;
    reject(JL_PI_IDENTITY);
    receipt.identity_abi[0] ^= 1;
    receipt.code_flags ^= 2;
    reject(JL_PI_FLAGS);
    receipt.code_flags ^= 2;
    receipt.build.hi ^= 1;
    reject(JL_PI_PROVIDER);
    receipt.build.hi ^= 1;
    blobs[1].sha256[0] ^= 1;
    reject(JL_PI_HASH);
    blobs[1].sha256[0] ^= 1;
    symbols[0].signature = "ji";
    reject(JL_PI_SIGNATURE);
    symbols[0].signature = "jj";
    symbols[0].name = "ijl_absent";
    reject(JL_PI_UNRESOLVED);
    symbols[0].name = "ijl_box_int64";
    mutate(12, JL_PI_WIDTH);
    mutate(32, JL_PI_RUNTIME);
    mutate(64, JL_PI_REQUEST);
    mutate(96, JL_PI_JI);
    uint32_t entries, fixes;
    memcpy(&entries, bytes[1] + 128 + 16 * 5 + 4, 4);
    memcpy(&fixes, bytes[1] + 128 + 16 * 3 + 4, 4);
    mutate(entries + 16, JL_PI_IDENTITY);
    mutate(entries + 4, JL_PI_SIGNATURE);
    mutate(fixes + 16 + 7, JL_PI_FIXUP);
    mutate(fixes + 2 * 24 + 16 + 7, JL_PI_OVERFLOW);
    jl_wasm_set_engine_stack(512 * 1024);
    reject(JL_PI_STACK);
    jl_wasm_set_engine_stack(20 * 1024 * 1024);
    CHECK(charged() == before);
    puts("preflight rejected identity flags provider hash signature helper width R K ji witness ABI fixup overflow stack");
    if (!strcmp(mode, "exhaust")) {
        jl_wasm_reservation_t r = {0};
        CHECK(!jl_wasm_reserve(&r, first, JL_WASM_SLOT_LIMIT - charged() - 3));
        jl_wasm_retire(&r);
        reject(JL_PI_TABLE_FULL);
        CHECK(charged() == JL_WASM_SLOT_LIMIT - 3);
        puts("group refused with three slots left");
        active = NULL;
        return;
    }
    size_t old_span = jl_wasm_stack_span;
    int rollback = !strcmp(mode, "rollback"), compete = !strcmp(mode, "compete");
    int redefine = !strcmp(mode, "redefine");
    jl_pi_reason_t status = jl_wasm_pkg_install(pkg, &receipt);
    active = NULL;
    CHECK(!jl_wasm_install_busy() && jl_wasm_pkg_stats.reasons[JL_PI_BUSY] == 2);
    CHECK(charged() == before + 4 && jl_wasm_jit_table_size() == first + 4);
    jl_gc_collect(JL_GC_FULL);
    if (rollback || compete || redefine) {
        if (status != (rollback ? JL_PI_INSTANTIATE : JL_PI_WORLD))
            fprintf(stderr, "got %d\n", status);
        CHECK(status == (rollback ? JL_PI_INSTANTIATE : JL_PI_WORLD) && competing == compete);
        CHECK(!!redefined == redefine && (!redefine || jl_get_world_counter() == redefined));
        CHECK(retired() == 4 && jl_wasm_pkg_stats.retired == 4 && jl_wasm_pkg_stats.reasons[status] == 1);
        CHECK(!jl_wasm_pkg_stats.published && !jl_wasm_pkg_stats.slots && jl_wasm_stack_span == old_span);
        unchanged();
        if (compete)
            CHECK(jl_atomic_load_relaxed(&targets[1]->invoke) == jl_fptr_interpret_call_addr &&
                  !jl_atomic_load_relaxed(&targets[1]->specptr.fptr));
    }
    else {
        CHECK(!status && !retired() && jl_wasm_pkg_stats.published == 2 && jl_wasm_pkg_stats.slots == 4);
        CHECK(jl_wasm_stack_span == (20480 - 64 - 256 - 128) * 1024 && jl_wasm_stack_span < old_span);
        char *limit = jl_wasm_stack_limit;
        jl_set_stack_limit(jl_current_task->ptls, jl_current_task);
        CHECK(limit == jl_wasm_stack_limit && limit == jl_current_task->ptls->stack_limit);
        for (unsigned i = 0; i < 2; i++) {
            CHECK((uintptr_t)jl_atomic_load_relaxed(&targets[i]->specptr.fptr) == first + 2 * i);
            CHECK((uintptr_t)jl_atomic_load_relaxed(&targets[i]->invoke) == first + 2 * i + 1);
        }
        CHECK(jl_wasm_pkg_install(pkg, &receipt) == JL_PI_WORLD && charged() == before + 4);
    }
    printf("group first=%zu charged=%u retired=%u published=%u span=%zu->%zu\n",
           (size_t)first, charged(), retired(), jl_wasm_pkg_stats.published, old_span, jl_wasm_stack_span);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (getenv("PI_MODE"))
        jl_wasm_pkg_hook = inspect;
    return jl_repl_entrypoint(argc, argv);
}
