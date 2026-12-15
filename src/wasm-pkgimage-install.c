#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"
#include "julia_internal.h"
#include "julia_gcext.h"
#include "static_exports.h"
#include "wasm-pkgimage-install.h"
#include "wasm-pkgimage-private.h"
#include "wasm-code-publish.h"
#include <openssl/sha.h>

extern uint32_t jl_wasm_interrupts_forced;
jl_pi_stats_t jl_wasm_pkg_stats;

typedef struct group_t {
    struct group_t *next;
    uint32_t count, slots, entries, step, step_out;
    jl_pi_chunk_t chunks[];
} group_t;

typedef struct {
    group_t *group;
    jl_pi_binding_t *symbols;
    uint8_t *seen;
    size_t world;
    int committed;
} transaction_t;

static group_t *installed;

static void scan_code(int full) JL_NOTSAFEPOINT
{
    jl_ptls_t ptls = jl_current_task->ptls;
    for (group_t *g = installed; g; g = g->next) {
        for (uint32_t i = 0; i < g->count; i++) {
            jl_pi_chunk_t *c = g->chunks + i;
            for (uint32_t j = 0; j < c->nentries; j++)
                jl_gc_mark_queue_obj(ptls, (jl_value_t*)c->entries[j].ci);
            for (uint32_t j = 0; j < c->nroots; j++)
                if (c->roots[j].value)
                    jl_gc_mark_queue_obj(ptls, (jl_value_t*)c->roots[j].value);
        }
    }
}

static int entry_abi(const char *spec, const char *invoke)
{
    jl_wasm_pkg_key_t key = {0};
    key.width = sizeof(void*) * 8;
    key.return_abi = 2;
    key.invoke = JL_INVOKE_SPECSIG;
    return jl_wasm_pkg_entry_abi(&key, spec, invoke);
}

static jl_pi_reason_t source_status(jl_wasm_pkg_t *pkg, uint32_t ordinal, jl_code_instance_t *ci) JL_NOTSAFEPOINT
{
    size_t at = RECORDS + STRIDE * (ordinal - 1);
    jl_value_t *ir = jl_atomic_load_acquire(&ci->inferred);
    if (!ir || !jl_is_string(ir) || !jl_string_len(ir))
        return JL_PI_NO_IR;
    if (ir != jl_svecref(pkg, at + INFERRED))
        return JL_PI_REINFERRED;
    jl_svec_t *edges = jl_atomic_load_acquire(&ci->edges);
    if (!edges || (jl_value_t*)edges != jl_svecref(pkg, at + EDGES))
        return JL_PI_EDGE;
    return JL_PI_OK;
}

static jl_pi_reason_t resolve_roots(jl_pi_chunk_t *c, size_t world) JL_NOTSAFEPOINT
{
    for (uint32_t i = 0; i < c->nroots; i++) {
        jl_pi_root_t *root = c->roots + i;
        if (root->kind == 1)
            continue;
        jl_value_t *v = jl_wasm_pkg_root((jl_code_instance_t*)c->entries->ci, root->kind, root->index, world);
        if (!v || (root->value && root->value != v))
            return JL_PI_ROOT;
        for (uint32_t j = 0; j < i; j++)
            if (c->roots[j].value == v)
                return JL_PI_ROOT;
        root->value = v;
    }
    return JL_PI_OK;
}

static jl_pi_reason_t resolve_chunk(jl_pi_chunk_t *c, jl_wasm_pkg_t *pkg, const jl_pi_receipt_t *receipt) JL_CANSAFEPOINT
{
    jl_wasm_pkg_key_t key;
    memcpy(key.digest, receipt->pair.ji, 32);
    key.uuid = receipt->uuid;
    key.build = receipt->build;
    key.width = sizeof(void*) * 8;
    key.return_abi = 2;
    key.invoke = JL_INVOKE_SPECSIG;
    for (uint32_t j = 0; j < c->nentries; j++) {
        jl_pi_entry_t *entry = c->entries + j;
        key.ordinal = entry->ordinal;
        memcpy(key.witness, entry->witness, 32);
        jl_code_instance_t *ci;
        jl_wasm_pkg_status_t status = jl_wasm_pkg_lookup(pkg, &key, &ci);
        switch (status) {
        case JL_WASM_PKG_OK: break;
        case JL_WASM_PKG_WORLD: return JL_PI_WORLD;
        case JL_WASM_PKG_BUILD: return JL_PI_PROVIDER;
        case JL_WASM_PKG_OWNER: return JL_PI_OWNER;
        case JL_WASM_PKG_ABI: return JL_PI_SIGNATURE;
        case JL_WASM_PKG_SOURCE: {
            size_t at = RECORDS + STRIDE * (entry->ordinal - 1);
            jl_pi_reason_t reason = source_status(pkg, entry->ordinal, (jl_code_instance_t*)jl_svecref(pkg, at + OBJECT));
            return reason ? reason : JL_PI_IDENTITY;
        }
        default: return JL_PI_IDENTITY;
        }
        if (entry->ci && entry->ci != ci)
            return JL_PI_IDENTITY;
        entry->ci = ci;
    }
    return resolve_roots(c, jl_get_world_counter());
}

static jl_pi_reason_t prepare(transaction_t *t, jl_wasm_pkg_t *pkg, const jl_pi_receipt_t *receipt) JL_CANSAFEPOINT
{
    if (jl_options.use_pkgimages != JL_OPTIONS_USE_PKGIMAGES_EXISTING ||
        jl_options.use_compiled_modules == JL_OPTIONS_USE_COMPILED_MODULES_NO || jl_generating_output() ||
        jl_options.code_coverage || jl_options.malloc_log || receipt->code_flags != jl_cache_flags())
        return JL_PI_FLAGS;
    uint8_t digest[32];
    if (!SHA256((const unsigned char*)JL_WASM_PKG_IDENTITY_ABI, sizeof(JL_WASM_PKG_IDENTITY_ABI) - 1, digest) ||
        memcmp(digest, receipt->identity_abi, 32))
        return JL_PI_IDENTITY;
    if (memcmp(jl_wasm_pkg_digest(pkg), receipt->pair.ji, 32))
        return JL_PI_JI;
    uint32_t count = receipt->nchunks;
    if (!count || count > 256 || receipt->nsymbols > 8192)
        return JL_PI_LIMIT;
    if (!receipt->chunks || (receipt->nsymbols && !receipt->symbols))
        return JL_PI_LENGTH;
    size_t total = 0;
    for (uint32_t i = 0; i < count; i++) {
        const jl_pi_blob_t *b = receipt->chunks + i;
        if (b->length > 4 * 1024 * 1024 || (total += b->length) > 64 * 1024 * 1024)
            return JL_PI_LIMIT;
        if (!b->bytes || b->length != b->expected_length)
            return JL_PI_LENGTH;
        if (!SHA256(b->bytes, b->length, digest) || memcmp(digest, b->sha256, 32))
            return JL_PI_HASH;
    }
    t->symbols = (jl_pi_binding_t*)calloc(receipt->nsymbols + 1, sizeof(*t->symbols));
    t->seen = (uint8_t*)calloc(65537, 1);
    group_t *g = t->group = (group_t*)calloc(1, sizeof(*g) + count * sizeof(*g->chunks));
    if (!g || !t->symbols || !t->seen)
        return JL_PI_OUT_OF_MEMORY;
    uintptr_t first = jl_wasm_jit_table_size();
    jl_pi_reason_t skipped = JL_PI_OK;
    for (uint32_t i = 0; i < receipt->nsymbols; i++) {
        const jl_pi_symbol_t *s = receipt->symbols + i;
        if (!s->name || !*s->name || (i && strcmp(s[-1].name, s->name) >= 0))
            return JL_PI_ORDER;
        if (!s->signature)
            continue;
        t->symbols[i].signature = s->signature;
        uintptr_t slot = jl_wasm_pkg_helper(s->name, s->signature);
        if (slot && slot < first)
            t->symbols[i].address = slot;
    }
    jl_pi_map_t map = {t->symbols, receipt->nsymbols, receipt->sjlj, entry_abi};
    for (uint32_t i = 0; i < count; i++) {
        const jl_pi_blob_t *b = receipt->chunks + i;
        jl_pi_chunk_t *c = g->chunks + g->count++;
        jl_pi_reason_t status = jl_pi_prepare(c, b->bytes, b->length, &receipt->pair, i, &map, first);
        if (status)
            return status;
        for (uint32_t j = 0; j < c->nentries; j++) {
            uint32_t ordinal = c->entries[j].ordinal;
            if (t->seen[ordinal])
                return JL_PI_DUPLICATE;
            t->seen[ordinal] = 1;
        }
        status = resolve_chunk(c, pkg, receipt);
        if (t->world != jl_get_world_counter())
            return JL_PI_WORLD;
        // Ineligible chunks consume no slots. The remaining group is still
        // staged and published atomically at the current table suffix.
        if (status == JL_PI_WORLD || status == JL_PI_ROOT) {
            skipped = status;
            jl_pi_release(c, 0);
            memset(c, 0, sizeof(*c));
            g->count--;
            continue;
        }
        if (status)
            return status;
        if (c->slots > JL_WASM_SLOT_LIMIT - jl_wasm_slots_charged() - g->slots)
            return JL_PI_TABLE_FULL;
        g->slots += c->slots;
        g->entries += c->nentries;
        first += c->slots;
        if (g->step < c->step)
            g->step = c->step;
        if (g->step_out < c->step_out)
            g->step_out = c->step_out;
    }
    if (!g->count)
        return skipped;
    return jl_wasm_engine_step_fits(g->step, g->step_out) ? JL_PI_OK : JL_PI_STACK;
}

// A lookup that fails after the world advanced may have selected a replacement
// method, so the advance is the reason.
static jl_pi_reason_t resolve_in(transaction_t *t, jl_wasm_pkg_t *pkg, const jl_pi_receipt_t *receipt) JL_CANSAFEPOINT
{
    jl_pi_reason_t status = JL_PI_OK;
    for (uint32_t i = 0; !status && i < t->group->count; i++)
        status = resolve_chunk(t->group->chunks + i, pkg, receipt);
    return status && t->world != jl_get_world_counter() ? JL_PI_WORLD : status;
}

// Every lookup selected the method in the same world. No safepoint separates
// this last pass over the whole group from ownership transfer and publication.
static jl_pi_reason_t publishable(transaction_t *t, jl_wasm_pkg_t *pkg) JL_NOTSAFEPOINT
{
    group_t *g = t->group;
    if (t->world != jl_get_world_counter())
        return JL_PI_WORLD;
    if (!jl_wasm_engine_step_fits(g->step, g->step_out))
        return JL_PI_STACK;
    for (uint32_t i = 0; i < g->count; i++) {
        jl_pi_chunk_t *c = g->chunks + i;
        if (resolve_roots(c, t->world))
            return JL_PI_ROOT;
        for (uint32_t j = 0; j < c->nentries; j++) {
            jl_pi_entry_t *e = c->entries + j;
            jl_code_instance_t *ci = (jl_code_instance_t*)e->ci;
            jl_method_instance_t *mi = jl_get_ci_mi(ci);
            uint8_t flags = jl_atomic_load_relaxed(&ci->flags);
            if (ci->owner != jl_nothing || !(flags & JL_CI_FLAGS_NATIVE_CACHE_VALID) ||
                t->world < jl_atomic_load_relaxed(&ci->min_world) ||
                t->world > jl_atomic_load_acquire(&ci->max_world) ||
                jl_atomic_load_acquire(&ci->specptr.fptr) || jl_atomic_load_acquire(&ci->invoke) ||
                (flags & (JL_CI_FLAGS_SPECPTR_SPECIALIZED | JL_CI_FLAGS_INVOKE_MATCHES_SPECPTR)))
                return JL_PI_WORLD;
            jl_code_instance_t *other = jl_atomic_load_acquire(&mi->cache);
            while (other && other != ci)
                other = jl_atomic_load_relaxed(&other->next);
            if (!other)
                return JL_PI_WORLD;
            jl_pi_reason_t status = source_status(pkg, e->ordinal, ci);
            if (status)
                return status;
        }
    }
    return JL_PI_OK;
}

static jl_pi_reason_t install(transaction_t *t, jl_wasm_pkg_t *pkg, const jl_pi_receipt_t *receipt) JL_CANSAFEPOINT
{
    t->world = jl_get_world_counter();
    jl_pi_reason_t status = jl_pi_status(jl_wasm_install_probe());
    if (!status)
        status = prepare(t, pkg, receipt);
    if (status)
        return status;
    group_t *g = t->group;
    jl_gc_set_cb_root_scanner(scan_code, 1);
    status = publishable(t, pkg);
    for (uint32_t i = 0; !status && i < g->count; i++)
        status = jl_pi_stage(g->chunks + i);
    if (!status)
        status = resolve_in(t, pkg, receipt);
    if (!status)
        status = publishable(t, pkg);
    if (status)
        return status;

    g->next = installed;
    installed = g;
    t->committed = 1;
    jl_wasm_register_engine_step(g->step, g->step_out);
    jl_task_t *ct = jl_current_task;
    jl_set_stack_limit(ct->ptls, ct);
    for (uint32_t i = 0; i < g->count; i++) {
        jl_pi_chunk_t *c = g->chunks + i;
        for (uint32_t j = 0; j < c->nentries; j++) {
            jl_pi_entry_t *e = c->entries + j;
            jl_wasm_publish((jl_code_instance_t*)e->ci, e->spec, e->invoke, JL_INVOKE_SPECSIG);
        }
    }
    jl_wasm_pkg_stats.slots += g->slots;
    jl_wasm_pkg_stats.published += g->entries;
    for (uint32_t i = 0; i < g->count; i++) {
        jl_pi_chunk_t *c = g->chunks + i;
        for (uint32_t j = 0; j < c->nentries; j++)
            jl_wasm_end_shadowing((jl_code_instance_t*)c->entries[j].ci);
    }
    return JL_PI_OK;
}

jl_pi_reason_t jl_wasm_pkg_install(jl_wasm_pkg_t *pkg, const jl_pi_receipt_t *receipt)
{
    if (!jl_wasm_install_begin()) {
        jl_wasm_pkg_stats.reasons[JL_PI_BUSY]++;
        return JL_PI_BUSY;
    }
    jl_value_t *error = NULL;
    JL_GC_PUSH2(&pkg, &error);
    JL_SIGATOMIC_BEGIN();
    uint32_t forced = jl_wasm_interrupts_forced;
    transaction_t *t = (transaction_t*)calloc(1, sizeof(*t));
    jl_pi_reason_t status = JL_PI_OUT_OF_MEMORY;
    if (t) {
        JL_TRY {
            status = install(t, pkg, receipt);
        }
        JL_CATCH {
            jl_value_t *e = jl_current_exception(jl_current_task);
            status = t->committed ? JL_PI_OK : JL_PI_OUT_OF_MEMORY;
            if (t->committed || e != jl_memory_exception)
                error = e;
        }
        if (t->group) {
            for (uint32_t i = 0; i < t->group->count; i++) {
                jl_pi_chunk_t *c = t->group->chunks + i;
                if (!t->committed)
                    jl_wasm_pkg_stats.retired += c->reservation.count;
                jl_pi_release(c, t->committed);
            }
            if (!t->committed)
                free(t->group);
        }
        free(t->symbols);
        free(t->seen);
        free(t);
    }
    jl_wasm_install_end();
    jl_wasm_pkg_stats.reasons[status]++;
    if (!error && forced != jl_wasm_interrupts_forced)
        error = jl_interrupt_exception;
    if (error) {
        jl_current_task->ptls->defer_signal--;
        jl_throw(error);
    }
    JL_GC_POP();
    JL_SIGATOMIC_END();
    return status;
}
#endif
