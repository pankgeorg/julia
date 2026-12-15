#ifdef _OS_WASI_
// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_WASM_PKGIMAGE_H
#define JL_WASM_PKGIMAGE_H

#ifdef __cplusplus
extern "C" {
#endif

// The hook borrows a GC root. Retaining the snapshot requires rooting it.
typedef jl_svec_t jl_wasm_pkg_t;
extern void (*jl_wasm_pkg_hook)(jl_wasm_pkg_t *pkg);
int jl_wasm_pkg_snapshot(ios_t *f, jl_image_buf_t *buf, uint8_t digest[32]);
void jl_wasm_pkg_capture(jl_svec_t *result, const uint8_t digest[32]) JL_CANSAFEPOINT;
jl_wasm_pkg_t *jl_wasm_pkg_take(jl_value_t **args, int nargs) JL_NOTSAFEPOINT;

typedef enum {
    JL_WASM_PKG_OK, JL_WASM_PKG_INDEX, JL_WASM_PKG_OWNER, JL_WASM_PKG_SOURCE,
    JL_WASM_PKG_WORLD, JL_WASM_PKG_CACHE, JL_WASM_PKG_ABI, JL_WASM_PKG_METHOD,
    JL_WASM_PKG_BUILD, JL_WASM_PKG_DIGEST, JL_WASM_PKG_ROOT
} jl_wasm_pkg_status_t;

#define JL_WASM_PKG_IDENTITY_ABI "julia-wasm-ci-v1"

// In-memory lookup key. Ordinals are one-based indices in the original fixup vector.
typedef struct {
    uint8_t digest[32], witness[32];
    jl_uuid_t uuid, build;
    uint32_t ordinal;
    uint8_t width, return_abi, invoke;
} jl_wasm_pkg_key_t;

jl_module_t *jl_wasm_pkg_module(jl_wasm_pkg_t *pkg) JL_NOTSAFEPOINT;
const uint8_t *jl_wasm_pkg_digest(jl_wasm_pkg_t *pkg) JL_NOTSAFEPOINT;
uint32_t jl_wasm_pkg_count(jl_wasm_pkg_t *pkg) JL_NOTSAFEPOINT;
jl_wasm_pkg_status_t jl_wasm_pkg_describe(jl_wasm_pkg_t *pkg, uint32_t ordinal,
                                         jl_wasm_pkg_key_t *key) JL_CANSAFEPOINT;
jl_wasm_pkg_status_t jl_wasm_pkg_identify(jl_wasm_pkg_t *pkg, jl_code_instance_t *ci,
                                         jl_wasm_pkg_key_t *key) JL_CANSAFEPOINT;
jl_wasm_pkg_status_t jl_wasm_pkg_lookup(jl_wasm_pkg_t *pkg, const jl_wasm_pkg_key_t *key,
                                       jl_code_instance_t **out JL_OUT_ROOTED_BY_ARG(0)) JL_CANSAFEPOINT;
jl_wasm_pkg_status_t jl_wasm_pkg_frame(jl_wasm_pkg_t *pkg, const jl_wasm_pkg_key_t *key,
                                      jl_value_t *root) JL_CANSAFEPOINT;
enum { JL_WASM_METHOD_LITERAL = 2, JL_WASM_EDGE_MI, JL_WASM_EDGE_FUNCTION };
jl_value_t *jl_wasm_pkg_root(jl_code_instance_t *ci JL_PROPAGATES_ROOT, unsigned kind,
                             uint32_t index, size_t world) JL_NOTSAFEPOINT;
// Signatures use the static symbol table encoding, result first.
int jl_wasm_pkg_entry_abi(const jl_wasm_pkg_key_t *key, const char *spec, const char *invoke) JL_NOTSAFEPOINT;
uintptr_t jl_wasm_pkg_helper(const char *name, const char *signature) JL_NOTSAFEPOINT;

#ifdef __cplusplus
}
#endif
#endif
#endif
