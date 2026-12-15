#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"
#include "julia_internal.h"
#include "julia_gcext.h"
#include "wasm-pkgimage.h"
#include "wasm-pkgimage-private.h"
#include <openssl/sha.h>

void (*jl_wasm_pkg_hook)(jl_wasm_pkg_t *pkg);
static jl_wasm_pkg_t *pending;

static void mark_pending(int full) JL_NOTSAFEPOINT
{
    if (pending)
        jl_gc_mark_queue_obj(jl_current_task->ptls, (jl_value_t*)pending);
}

int jl_wasm_pkg_snapshot(ios_t *f, jl_image_buf_t *buf, uint8_t digest[32])
{
    pending = NULL;
    int64_t size = ios_filesize(f);
    if (size <= 0 || size > 64 * 1024 * 1024 || ios_readprep(f, size) != (size_t)size)
        return 0;
    buf->data = f->buf;
    buf->size = size;
    return SHA256((const unsigned char*)buf->data, buf->size, digest) != NULL;
}

void jl_wasm_pkg_capture(jl_svec_t *result, const uint8_t digest[32])
{
    jl_array_t *modules = (jl_array_t*)jl_svecref(result, 0);
    jl_array_t *methods = (jl_array_t*)jl_svecref(result, 2);
    size_t n = jl_array_nrows(methods);
    if (jl_array_nrows(modules) != 1 || !n || n > 65536)
        return;
    jl_value_t *utils = jl_get_global(jl_base_module, jl_symbol("ReinferUtils"));
    if (!utils || !jl_is_module(utils))
        return;
    jl_value_t *verify = jl_get_function((jl_module_t*)utils, "insert_backedges");
    if (!verify)
        return;
    jl_wasm_pkg_t *pkg = NULL;
    JL_GC_PUSH2(&verify, &pkg);
    jl_gc_set_cb_root_scanner(mark_pending, 1);
    pkg = jl_alloc_svec(RECORDS + STRIDE * n);
    jl_svecset(pkg, MODULE, jl_array_ptr_ref(modules, 0));
    jl_svecset(pkg, DIGEST, jl_pchar_to_string((const char*)digest, 32));
    jl_svecset(pkg, METHODS, methods);
    jl_svecset(pkg, VERIFY, verify);
    for (size_t i = 0; i < n; i++) {
        jl_value_t *obj = jl_array_ptr_ref(methods, i);
        size_t at = RECORDS + STRIDE * i;
        jl_svecset(pkg, at + OBJECT, obj);
        if (!jl_is_code_instance(obj))
            continue;
        jl_code_instance_t *ci = (jl_code_instance_t*)obj;
        jl_value_t *ir = jl_atomic_load_relaxed(&ci->inferred);
        jl_svec_t *edges = jl_atomic_load_relaxed(&ci->edges);
        if (ir)
            jl_svecset(pkg, at + INFERRED, ir);
        if (edges)
            jl_svecset(pkg, at + EDGES, edges);
    }
    pending = pkg;
    JL_GC_POP();
}

// Only this exact verifier call consumes the snapshot. An overlapping restore
// can displace an unclaimed snapshot, never associate it with another vector.
jl_wasm_pkg_t *jl_wasm_pkg_take(jl_value_t **args, int nargs) JL_NOTSAFEPOINT
{
    if (!pending || nargs != 2 || args[1] != jl_svecref(pending, METHODS) ||
        args[0] != jl_svecref(pending, VERIFY))
        return NULL;
    jl_wasm_pkg_t *pkg = pending;
    pending = NULL;
    return pkg;
}

jl_module_t *jl_wasm_pkg_module(jl_wasm_pkg_t *pkg) JL_NOTSAFEPOINT
{
    return (jl_module_t*)jl_svecref(pkg, MODULE);
}

const uint8_t *jl_wasm_pkg_digest(jl_wasm_pkg_t *pkg) JL_NOTSAFEPOINT
{
    return (const uint8_t*)jl_string_data(jl_svecref(pkg, DIGEST));
}

uint32_t jl_wasm_pkg_count(jl_wasm_pkg_t *pkg) JL_NOTSAFEPOINT
{
    return (jl_svec_len(pkg) - RECORDS) / STRIDE;
}

static uint32_t unique_ordinal(jl_wasm_pkg_t *pkg, jl_value_t *obj) JL_NOTSAFEPOINT
{
    uint32_t found = 0;
    for (uint32_t i = 0; i < jl_wasm_pkg_count(pkg); i++) {
        if (jl_svecref(pkg, RECORDS + STRIDE * i + OBJECT) == obj) {
            if (found)
                return 0;
            found = i + 1;
        }
    }
    return found;
}

static int cached(jl_method_instance_t *mi, jl_code_instance_t *ci) JL_NOTSAFEPOINT
{
    if (!(jl_atomic_load_relaxed(&ci->flags) & JL_CI_FLAGS_NATIVE_CACHE_VALID))
        return 0;
    for (jl_code_instance_t *c = jl_atomic_load_acquire(&mi->cache); c; c = jl_atomic_load_relaxed(&c->next))
        if (c == ci)
            return 1;
    return 0;
}

// The exact .ji and two fixup ordinals bind the serialized definition and edge
// graph. Only the verified, unchanged graph and compressed IR can supply a key.
static int witness(jl_wasm_pkg_key_t *key, uint32_t method, jl_value_t *ir, size_t edges)
{
    if (edges > UINT32_MAX)
        return 0;
    const uint64_t ids[] = {key->uuid.hi, key->uuid.lo, key->build.hi, key->build.lo};
    const uint32_t indices[] = {key->ordinal, method, (uint32_t)edges};
    struct {
        unsigned char domain[sizeof(JL_WASM_PKG_IDENTITY_ABI) - 1];
        uint8_t digest[32], ids[sizeof(ids)], indices[sizeof(indices)], abi[3], ir[32];
    } input;
    static_assert(sizeof(input) == 127, "unexpected CI witness padding");
    memcpy(input.domain, JL_WASM_PKG_IDENTITY_ABI, sizeof(input.domain));
    memcpy(input.digest, key->digest, 32);
    memcpy(input.ids, ids, sizeof(ids));
    memcpy(input.indices, indices, sizeof(indices));
    input.abi[0] = key->width;
    input.abi[1] = key->return_abi;
    input.abi[2] = key->invoke;
    return SHA256((const unsigned char*)jl_string_data(ir), jl_string_len(ir), input.ir) &&
           SHA256((const unsigned char*)&input, sizeof(input), key->witness);
}

enum { RETURN_REGISTER = 2 };

static jl_wasm_pkg_status_t describe(jl_wasm_pkg_t *pkg, uint32_t ordinal,
                                      jl_wasm_pkg_key_t *key, jl_code_instance_t **out) JL_CANSAFEPOINT
{
    if (!ordinal || ordinal > jl_wasm_pkg_count(pkg))
        return JL_WASM_PKG_INDEX;
    size_t at = RECORDS + STRIDE * (ordinal - 1);
    jl_value_t *obj = jl_svecref(pkg, at + OBJECT);
    if (!jl_is_code_instance(obj) || unique_ordinal(pkg, obj) != ordinal)
        return JL_WASM_PKG_INDEX;
    jl_code_instance_t *ci = (jl_code_instance_t*)obj;
    if (ci->owner != jl_nothing)
        return JL_WASM_PKG_OWNER;
    if (!jl_is_method_instance(ci->def))
        return JL_WASM_PKG_ABI;
    jl_method_instance_t *mi = (jl_method_instance_t*)ci->def;
    if (!jl_is_method(mi->def.value))
        return JL_WASM_PKG_METHOD;
    jl_method_t *m = mi->def.method;
    jl_module_t *mod = jl_wasm_pkg_module(pkg);
    size_t image = jl_external_blob_index((jl_value_t*)mod);
    uint32_t method = unique_ordinal(pkg, mi->def.value);
    if (m->module != mod || image == (size_t)-1 || !method ||
        jl_external_blob_index(obj) != image || jl_external_blob_index(mi->def.value) != image)
        return JL_WASM_PKG_METHOD;

    // A singleton function, one unboxed machine integer and an unboxed integer result.
    jl_value_t *sig = mi->specTypes;
    if (sig != m->sig || !jl_is_dispatch_tupletype(sig) || jl_nparams(sig) != 2 ||
        !jl_is_datatype(jl_tparam0(sig)) || !jl_is_datatype_singleton((jl_datatype_t*)jl_tparam0(sig)) ||
        jl_tparam1(sig) != (jl_value_t*)jl_long_type || ci->rettype != (jl_value_t*)jl_long_type ||
        ci->rettype_const || m->isva || m->nargs != 2 || m->external_mt ||
        m->is_for_opaque_closure || jl_svec_len(mi->sparam_vals))
        return JL_WASM_PKG_ABI;
    size_t world = jl_get_world_counter(), min = 0, max = ~(size_t)0;
    if (world == ~(size_t)0)
        return JL_WASM_PKG_WORLD;
    jl_value_t *match = jl_gf_invoke_lookup_worlds(sig, jl_nothing, world, &min, &max);
    if (match == jl_nothing || ((jl_method_match_t*)match)->method != m)
        return JL_WASM_PKG_METHOD;
    if (world != jl_get_world_counter() || world < jl_atomic_load_relaxed(&ci->min_world) ||
        world > jl_atomic_load_acquire(&ci->max_world))
        return JL_WASM_PKG_WORLD;
    if (!cached(mi, ci))
        return JL_WASM_PKG_CACHE;
    jl_value_t *ir = jl_atomic_load_acquire(&ci->inferred);
    jl_svec_t *edges = jl_atomic_load_acquire(&ci->edges);
    if (!ir || !jl_is_string(ir) || !jl_string_len(ir) || ir != jl_svecref(pkg, at + INFERRED) ||
        !edges || (jl_value_t*)edges != jl_svecref(pkg, at + EDGES))
        return JL_WASM_PKG_SOURCE;
    memcpy(key->digest, jl_wasm_pkg_digest(pkg), 32);
    key->uuid = mod->uuid;
    key->build = mod->build_id;
    key->ordinal = ordinal;
    key->width = 8 * sizeof(void*);
    key->return_abi = RETURN_REGISTER;
    key->invoke = JL_INVOKE_SPECSIG;
    if (!witness(key, method, ir, jl_svec_len(edges)))
        return JL_WASM_PKG_SOURCE;
    *out = ci;
    return JL_WASM_PKG_OK;
}

jl_wasm_pkg_status_t jl_wasm_pkg_describe(jl_wasm_pkg_t *pkg, uint32_t ordinal, jl_wasm_pkg_key_t *key)
{
    jl_code_instance_t *ci;
    return describe(pkg, ordinal, key, &ci);
}

jl_wasm_pkg_status_t jl_wasm_pkg_identify(jl_wasm_pkg_t *pkg, jl_code_instance_t *ci, jl_wasm_pkg_key_t *key)
{
    if (ci->owner != jl_nothing)
        return JL_WASM_PKG_OWNER;
    return jl_wasm_pkg_describe(pkg, unique_ordinal(pkg, (jl_value_t*)ci), key);
}

jl_wasm_pkg_status_t jl_wasm_pkg_lookup(jl_wasm_pkg_t *pkg, const jl_wasm_pkg_key_t *key,
                                       jl_code_instance_t **out)
{
    *out = NULL;
    jl_wasm_pkg_key_t actual;
    jl_code_instance_t *ci;
    jl_wasm_pkg_status_t status = describe(pkg, key->ordinal, &actual, &ci);
    if (status != JL_WASM_PKG_OK)
        return status;
    if (memcmp(key->digest, actual.digest, 32))
        return JL_WASM_PKG_DIGEST;
    if (key->uuid.hi != actual.uuid.hi || key->uuid.lo != actual.uuid.lo ||
        key->build.hi != actual.build.hi || key->build.lo != actual.build.lo)
        return JL_WASM_PKG_BUILD;
    if (key->width != actual.width || key->return_abi != actual.return_abi || key->invoke != actual.invoke)
        return JL_WASM_PKG_ABI;
    if (memcmp(key->witness, actual.witness, 32))
        return JL_WASM_PKG_SOURCE;
    *out = ci;
    return JL_WASM_PKG_OK;
}

jl_wasm_pkg_status_t jl_wasm_pkg_frame(jl_wasm_pkg_t *pkg, const jl_wasm_pkg_key_t *key, jl_value_t *root)
{
    jl_code_instance_t *ci;
    jl_wasm_pkg_status_t status = jl_wasm_pkg_lookup(pkg, key, &ci);
    if (status != JL_WASM_PKG_OK)
        return status;
    return root == (jl_value_t*)ci ? JL_WASM_PKG_OK : JL_WASM_PKG_ROOT;
}

jl_value_t *jl_wasm_pkg_root(jl_code_instance_t *ci, unsigned kind, uint32_t index, size_t world)
{
    if (!index || index > 65536)
        return NULL;
    if (kind == JL_WASM_METHOD_LITERAL) {
        jl_method_t *m = jl_get_ci_mi(ci)->def.method;
        jl_array_t *roots = m->roots;
        if (!roots || index > jl_array_nrows(roots) || jl_array_nrows(roots) > 65536)
            return NULL;
        jl_value_t *v = jl_array_ptr_ref(roots, index - 1);
        if (!v || jl_external_blob_index(v) != jl_external_blob_index((jl_value_t*)ci))
            return NULL;
        jl_datatype_t *dt = (jl_datatype_t*)jl_typeof(v);
        if (!jl_is_mutable(dt) || jl_datatype_nfields(dt) != 1 || jl_field_isatomic(dt, 0) ||
            jl_field_isconst(dt, 0) || jl_field_type_concrete(dt, 0) != (jl_value_t*)jl_long_type)
            return NULL;
        for (size_t j = 0; j < jl_array_nrows(roots); j++)
            if (j != index - 1 && jl_array_ptr_ref(roots, j) == v)
                return NULL;
        return v;
    }
    jl_svec_t *edges = jl_atomic_load_acquire(&ci->edges);
    if (!edges || index > jl_svec_len(edges) || jl_svec_len(edges) > 65536)
        return NULL;
    jl_value_t *edge = jl_svecref(edges, index - 1);
    if (!edge || !jl_is_code_instance(edge))
        return NULL;
    jl_code_instance_t *target = (jl_code_instance_t*)edge;
    if (target->owner != jl_nothing || !jl_is_method_instance(target->def) ||
        world < jl_atomic_load_relaxed(&target->min_world) || world > jl_atomic_load_acquire(&target->max_world))
        return NULL;
    jl_method_instance_t *mi = (jl_method_instance_t*)target->def;
    jl_value_t *sig = mi->specTypes;
    if (!jl_is_method(mi->def.value) || mi->def.method->is_for_opaque_closure ||
        !jl_is_dispatch_tupletype(sig) || jl_nparams(sig) != 2 || !jl_is_datatype(jl_tparam0(sig)) ||
        !jl_is_datatype_singleton((jl_datatype_t*)jl_tparam0(sig)) ||
        jl_tparam1(sig) != (jl_value_t*)jl_long_type || target->rettype != (jl_value_t*)jl_long_type)
        return NULL;
    if (kind == JL_WASM_EDGE_MI)
        return (jl_value_t*)mi;
    if (kind == JL_WASM_EDGE_FUNCTION)
        return ((jl_datatype_t*)jl_tparam0(sig))->instance;
    return NULL;
}

int jl_wasm_pkg_entry_abi(const jl_wasm_pkg_key_t *key, const char *spec, const char *invoke) JL_NOTSAFEPOINT
{
    if (!spec || !invoke || key->width != 8 * sizeof(void*) ||
        key->return_abi != RETURN_REGISTER || key->invoke != JL_INVOKE_SPECSIG)
        return 0;
#ifdef _P64
    return !strcmp(spec, "jjjj") && !strcmp(invoke, "jjjij");
#else
    return !strcmp(spec, "iiii") && !strcmp(invoke, "iiiii");
#endif
}

extern __int128 __multi3(__int128, __int128);

uintptr_t jl_wasm_pkg_helper(const char *name, const char *signature) JL_NOTSAFEPOINT
{
    if (!name || !signature)
        return 0;
#ifdef _P64
    const char *multiply = "vjjjjj";
#else
    const char *multiply = "vijjjj";
#endif
    if (!strcmp(name, "__multi3"))
        return !strcmp(signature, multiply) ? (uintptr_t)&__multi3 : 0;
    if (strcmp(name, "jl_wasm_stack_check") && strcmp(name, "jl_wasm_safepoint_poll") &&
        strcmp(name, "jl_invoke") && strcmp(name, "ijl_invoke") &&
        strcmp(name, "jl_get_pgcstack") && strcmp(name, "ijl_get_pgcstack") &&
        strcmp(name, "jl_box_int64") && strcmp(name, "ijl_box_int64") &&
        strcmp(name, "jl_box_int32") && strcmp(name, "ijl_box_int32"))
        return 0;
    jl_static_symbol_info_t info;
    if (!jl_static_symbol_find(NULL, name, &info) || !info.is_function || !info.signature ||
        strpbrk(info.signature, "?.") || strcmp(info.signature, signature))
        return 0;
    return (uintptr_t)info.address;
}
#endif
