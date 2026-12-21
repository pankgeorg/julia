// This file is a part of Julia. License is MIT: https://julialang.org/license

#include <string.h>
#include <stdio.h>

#include "julia.h"
#include "julia_internal.h"
#include "processor.h"
#include "julia_assert.h"
#if defined(_CPU_WASM_)
#include "wasm-limits.h"
#endif

#ifndef _OS_WINDOWS_
#include <sys/mman.h>
#if defined(_OS_DARWIN_) && !defined(MAP_ANONYMOUS)
#define MAP_ANONYMOUS MAP_ANON
#endif
#endif

#include "support/ios.h"
#include "support/strhash.h"

// --- library symbol lookup ---
jl_value_t *jl_libdl_dlopen_func JL_GLOBALLY_ROOTED;

// map from user-specified lib names to handles
static htable_t libMap;
static jl_mutex_t libmap_lock;

void *jl_get_library_(const char *f_lib, int throw_err) JL_CANSAFEPOINT
{
    if (f_lib == NULL)
        return jl_RTLD_DEFAULT_handle;
    if (f_lib == JL_EXE_LIBNAME)
        return jl_exe_handle;
    if (f_lib == JL_LIBJULIA_INTERNAL_DL_LIBNAME)
        return jl_libjulia_internal_handle;
    if (f_lib == JL_LIBJULIA_DL_LIBNAME)
        return jl_libjulia_handle;
    JL_LOCK(&libmap_lock);
    // This is the only operation we do on the map, which doesn't invalidate
    // any references or iterators.
    void **map_slot = strhash_bp(&libMap, (void*)f_lib);
    void *hnd = *map_slot;
    if (hnd == HT_NOTFOUND) {
        hnd = jl_load_dynamic_library(f_lib, JL_RTLD_DEFAULT, throw_err);
        if (hnd != NULL)
            *map_slot = hnd;
    }
    JL_UNLOCK(&libmap_lock);
    return hnd;
}

JL_DLLEXPORT
void *jl_load_and_lookup(const char *f_lib, const char *f_name, _Atomic(void*) *hnd)
{
    void *handle = jl_atomic_load_acquire(hnd);
    if (!handle)
        jl_atomic_store_release(hnd, (handle = jl_get_library(f_lib)));
    void * ptr;
    jl_dlsym(handle, f_name, &ptr, 1, 1);
    return ptr;
}

// jl_load_and_lookup, but with library computed at run time on first call
JL_DLLEXPORT
void *jl_lazy_load_and_lookup(jl_value_t *lib_val, jl_value_t *f_name)
{
    void *lib_ptr;
    const char *fname_str;

    if (jl_is_symbol(f_name))
        fname_str = jl_symbol_name((jl_sym_t*)f_name);
    else if (jl_is_string(f_name))
        fname_str = jl_string_data(f_name);
    else
        jl_type_error("cglobal/ccall function name", (jl_value_t*)jl_symbol_type, f_name);

    if (lib_val) {
        if (jl_is_symbol(lib_val))
            lib_ptr = jl_get_library(jl_symbol_name((jl_sym_t*)lib_val));
        else if (jl_is_string(lib_val))
            lib_ptr = jl_get_library(jl_string_data(lib_val));
        else if (jl_libdl_dlopen_func != NULL) {
            lib_ptr = jl_unbox_voidpointer(jl_apply_generic(jl_libdl_dlopen_func, &lib_val, 1));
        } else
            jl_type_error("cglobal/ccall", (jl_value_t*)jl_symbol_type, lib_val);
    }
    else {
        // If the user didn't supply a library name, try to find it now from the runtime value of f_name
        lib_ptr = jl_get_library(jl_dlfind(fname_str));
    }

    void *ptr;
    jl_dlsym(lib_ptr, fname_str, &ptr, 1, 1);
    return ptr;
}

// miscellany

JL_DLLEXPORT
jl_value_t *jl_get_JIT(void) JL_CANSAFEPOINT
{
    const char *JITName = "ORCJIT";
    return jl_pchar_to_string(JITName, strlen(JITName));
}

#ifndef MAXHOSTNAMELEN
# define MAXHOSTNAMELEN 256
#endif

// Form a file name from a pattern made by replacing tokens,
// similar to many of those provided by ssh_config TOKENS:
//
//           %%    A literal `%'.
//           %p    The process PID
//           %d    Local user's home directory.
//           %i    The local user ID.
//           %L    The local hostname.
//           %l    The local hostname, including the domain name.
//           %u    The local username.
JL_DLLEXPORT char *jl_format_filename(const char *output_pattern) JL_NOTSAFEPOINT
{
    ios_t buf;
    ios_mem(&buf, 128);
    int special = 0;
    char hostname[MAXHOSTNAMELEN + 1];
    uv_passwd_t pwd;
    int got_pwd = 0;
    for (const char *p = output_pattern; *p; p++) {
        char c = *p;
        if (special) {
            if (!got_pwd && (c == 'i' || c == 'd' || c == 'u')) {
                int r = uv_os_get_passwd(&pwd);
                if (r == 0)
                    got_pwd = 1;
            }
            switch (c) {
            case 'p':
                ios_printf(&buf, "%d", (int)uv_os_getpid());
                break;
            case 'd':
                if (got_pwd)
                    ios_puts(pwd.homedir, &buf);
                break;
            case 'i':
                if (got_pwd)
                    ios_printf(&buf, "%ld", (long)pwd.uid);
                break;
            case 'l':
            case 'L':
                if (gethostname(hostname, sizeof(hostname)) == 0) {
                    hostname[sizeof(hostname) - 1] = '\0'; /* Null terminate, just to be safe. */
                    ios_puts(hostname, &buf);
                }
#if !defined(_OS_WINDOWS_) && !defined(_OS_WASI_)
                if (c == 'l' && getdomainname(hostname, sizeof(hostname)) == 0) {
                    hostname[sizeof(hostname) - 1] = '\0'; /* Null terminate, just to be safe. */
                    ios_puts(hostname, &buf);
                }
#endif
                break;
            case 'u':
                if (got_pwd)
                    ios_puts(pwd.username, &buf);
                break;
            default:
                ios_putc(c, &buf);
                break;
            }
            special = 0;
        }
        else if (c == '%') {
            special = 1;
        }
        else {
            ios_putc(c, &buf);
        }
    }
    if (got_pwd)
        uv_os_free_passwd(&pwd);
    size_t len;
    // ios_take_buffer nul-terminates and transfers ownership to caller
    return ios_take_buffer(&buf, &len);
}


static uv_mutex_t trampoline_lock; // for accesses to the cache and freelist

static void *trampoline_freelist;

static void *trampoline_alloc(void) JL_NOTSAFEPOINT // lock taken by caller
{
    const int sz = 64; // oversized for most platforms. todo: use precise value?
    if (!trampoline_freelist) {
        int last_errno = errno;
#ifdef _OS_WINDOWS_
        DWORD last_error = GetLastError();
        void *mem = VirtualAlloc(NULL, jl_page_size,
                MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (mem == NULL)
            jl_throw(jl_memory_exception);
        SetLastError(last_error);
#else
        void *mem = mmap(0, jl_page_size, PROT_READ | PROT_WRITE | PROT_EXEC,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        errno = last_errno;
        if (mem == MAP_FAILED)
            jl_throw(jl_memory_exception);
#endif
        errno = last_errno;
        void *next = NULL;
        assert(sz < jl_page_size);
        for (size_t i = 0; i + sz <= jl_page_size; i += sz) {
            void **curr = (void**)((char*)mem + i);
            *curr = next;
            next = (void*)curr;
        }
        trampoline_freelist = next;
    }
    void *tramp = trampoline_freelist;
    trampoline_freelist = *(void**)tramp;
    return tramp;
}

static void trampoline_free(void *tramp) JL_NOTSAFEPOINT    // lock taken by caller
{
    *(void**)tramp = trampoline_freelist;
    trampoline_freelist = tramp;
}

static void trampoline_deleter(void **f) JL_NOTSAFEPOINT
{
    void *tramp = f[0];
    void *fobj = f[1];
    void *cache = f[2];
    void *nval = f[3];
    f[0] = NULL;
    f[2] = NULL;
    f[3] = NULL;
    uv_mutex_lock(&trampoline_lock);
    if (tramp)
        trampoline_free(tramp);
    if (fobj && cache)
        ptrhash_remove((htable_t*)cache, fobj);
    if (nval)
        free(nval);
    uv_mutex_unlock(&trampoline_lock);
}

typedef void *(*init_trampoline_t)(void *tramp, void **nval) JL_NOTSAFEPOINT;

// `ty` still has free type variables after instantiation, so it uses a static parameter with no value
static void JL_NORETURN cfunction_sparam_error(jl_value_t *ty, jl_unionall_t *env, jl_value_t **vals)
{
    for (size_t i = 0; jl_is_unionall(env); i++, env = (jl_unionall_t*)env->body) {
        if (jl_sparam_defined_value(vals[i]) == NULL && jl_has_typevar(ty, env->var))
            jl_undefined_var_error(env->var->name, (jl_value_t*)jl_static_parameter_sym);
    }
    jl_error("cfunction: could not resolve the static parameters of a callback argument type");
}

// Use of `cache` is not clobbered in JL_TRY
JL_GCC_IGNORE_START("-Wclobbered")
JL_DLLEXPORT
jl_value_t *jl_get_cfunction_trampoline(
    // dynamic inputs:
    jl_value_t *fobj,
    jl_datatype_t *result_type,
    // call-site constants:
    htable_t *cache, // weakref htable indexed by (fobj, vals)
    jl_svec_t *fill,
    init_trampoline_t init_trampoline,
    jl_unionall_t *env,
    jl_value_t **vals)
{
    // lookup (fobj, vals) in cache
    uv_mutex_lock(&trampoline_lock);
    if (!cache->table)
        htable_new(cache, 1);
    if (fill != jl_emptysvec) {
        htable_t **cache2 = (htable_t**)ptrhash_bp(cache, (void*)vals);
        cache = *cache2;
        if ((void*)cache == HT_NOTFOUND) {
            cache = htable_new((htable_t*)malloc_s(sizeof(htable_t)), 1);
            *cache2 = cache;
        }
    }
    void *tramp = ptrhash_get(cache, (void*)fobj);
    uv_mutex_unlock(&trampoline_lock);
    if (tramp != HT_NOTFOUND) {
        assert((jl_datatype_t*)jl_typeof(tramp) == result_type);
        return (jl_value_t*)tramp;
    }

    // not found, allocate a new one
    size_t n = jl_svec_len(fill);
    size_t nenv = n > 0 ? jl_subtype_env_size((jl_value_t*)env) : 0;
    jl_value_t **defvals;
    JL_GC_PUSHARGS(defvals, nenv);
    // read pinned markers as their representative, like `jl_sparam_slot_value`
    for (size_t i = 0; i < nenv; i++) {
        jl_value_t *v = jl_sparam_defined_value(vals[i]);
        defvals[i] = v ? v : vals[i];
    }
    void **nval = (void**)malloc_s(sizeof(void*) * (n + 1));
    nval[0] = (void*)fobj;
    jl_value_t *result;
    JL_TRY {
        for (size_t i = 0; i < n; i++) {
            jl_value_t *fill_type = jl_svecref(fill, i);
            jl_value_t *sparam_val = jl_instantiate_type_in_env(fill_type, env, defvals);
            if (jl_has_free_typevars(sparam_val))
                cfunction_sparam_error(fill_type, env, vals);
            if (sparam_val != (jl_value_t*)jl_any_type)
                if (!jl_is_concrete_type(sparam_val) || !jl_is_immutable(sparam_val))
                    sparam_val = NULL;
            nval[i + 1] = (void*)sparam_val;
        }
        int permanent =
            (result_type == jl_voidpointer_type) ||
            jl_is_concrete_type(fobj) ||
            (((jl_datatype_t*)jl_typeof(fobj))->instance == fobj);
        if (jl_is_unionall(fobj)) {
            jl_value_t *uw = jl_unwrap_unionall(fobj);
            if (jl_is_datatype(uw) && ((jl_datatype_t*)uw)->name->wrapper == fobj)
                permanent = 1;
        }
        if (permanent) {
            jl_task_t *ct = jl_current_task;
            result = jl_gc_permobj(ct->ptls, sizeof(jl_taggedvalue_t) + jl_datatype_size(result_type), result_type, 0);
            memset(result, 0, jl_datatype_size(result_type));
        }
        else {
            result = jl_new_struct_uninit(result_type);
        }
        if (result_type != jl_voidpointer_type) {
            assert(jl_datatype_size(result_type) == sizeof(void*) * 4);
            ((void**)result)[1] = (void*)fobj;
        }
        if (!permanent) {
            jl_task_t *ct = jl_current_task;
            jl_gc_add_ptr_finalizer(ct->ptls, result, (void*)(uintptr_t)&trampoline_deleter);
            ((void**)result)[2] = (void*)cache;
            ((void**)result)[3] = (void*)nval;
        }
    }
    JL_CATCH {
        free(nval);
        jl_rethrow();
    }
    uv_mutex_lock(&trampoline_lock);
    tramp = trampoline_alloc();
    ((void**)result)[0] = tramp;
    init_trampoline(tramp, nval);
    ptrhash_put(cache, (void*)fobj, result);
    uv_mutex_unlock(&trampoline_lock);
    JL_GC_POP();
    return result;
}
JL_GCC_IGNORE_STOP

struct cfuncdata_t {
    _Atomic(void *) fptr;
    _Atomic(size_t) last_world;
    jl_code_instance_t** plast_codeinst;
    jl_code_instance_t* last_codeinst;
    void *unspecialized;
    jl_value_t *const *const declrt;
    jl_value_t *const *const sigt;
    size_t flags;
};

static inline const char *name_from_method_instance(jl_method_instance_t *mi) JL_NOTSAFEPOINT
{
    assert(jl_is_method_instance(mi));
    return jl_is_method(mi->def.method) ? jl_symbol_name(mi->def.method->name) : "top-level scope";
}

static jl_mutex_t cfun_lock;

// (get_abi_converter / method table mutating thread)
// release jl_world_counter
// release theFptr
// release last_world_v
//
// (dispatch site)
// acquire last_world_v
// acquire theFptr
// read jl_world_counter
//
// The above ordering requirements are intended to guarantee that if the
// dispatch site observes last_world == jl_world_counter then the loaded
// fptr is consistent with both of them, meaning it was published for
// exactly that world.
JL_DLLEXPORT
void *jl_get_abi_converter(jl_task_t *ct, void *data)
{
    struct cfuncdata_t *cfuncdata = (struct cfuncdata_t*)data;
    jl_value_t *sigt = *cfuncdata->sigt;
    JL_GC_PROMISE_ROOTED(sigt);
    jl_value_t *declrt = *cfuncdata->declrt;
    JL_GC_PROMISE_ROOTED(declrt);
    int specsig = cfuncdata->flags & 1;
    jl_value_t *mi;
    jl_code_instance_t *codeinst;
    size_t world;
    // check first, while behind this lock, of the validity of the current contents of this cfunc thunk
    JL_LOCK(&cfun_lock);
    do {
        size_t last_world_v = jl_atomic_load_relaxed(&cfuncdata->last_world);
        void *f = jl_atomic_load_relaxed(&cfuncdata->fptr);
        jl_code_instance_t *last_ci = cfuncdata->plast_codeinst ? *cfuncdata->plast_codeinst : NULL;
        JL_GC_PROMISE_ROOTED(last_ci); // cached CI is retained by the MI cache or by an image literal root slot
        world = jl_atomic_load_acquire(&jl_world_counter);
        ct->world_age = world;
        if (world == last_world_v) {
            JL_UNLOCK(&cfun_lock);
            return f;
        }
        mi = jl_get_specialization1((jl_tupletype_t*)sigt, world);
        if (f != NULL) {
            if (last_ci == NULL) {
                if (mi == jl_nothing) {
                    jl_atomic_store_release(&cfuncdata->last_world, world);
                    JL_UNLOCK(&cfun_lock);
                    return f;
                }
            }
            else {
                if ((jl_value_t*)jl_get_ci_mi(last_ci) == mi && jl_atomic_load_relaxed(&last_ci->max_world) >= world) { // same dispatch and source
                    jl_atomic_store_release(&cfuncdata->last_world, world);
                    JL_UNLOCK(&cfun_lock);
                    return f;
                }
            }
        }
#ifdef _CPU_WASM_
        // Every linked callback has an AOT dispatcher for worlds where its
        // compiled Julia entry point is unavailable.
        void *fallback = cfuncdata->unspecialized;
        if (fallback) {
            cfuncdata->plast_codeinst = NULL;
            cfuncdata->last_codeinst = NULL;
            jl_atomic_store_release(&cfuncdata->fptr, fallback);
            jl_atomic_store_release(&cfuncdata->last_world, world);
            JL_UNLOCK(&cfun_lock);
            return fallback;
        }
#endif
        JL_UNLOCK(&cfun_lock);
        // next, try to figure out what the target should look like (outside of the lock since this is very slow)
        codeinst = mi != jl_nothing ? jl_type_infer((jl_method_instance_t*)mi, world, SOURCE_MODE_ABI, jl_options.trim) : NULL;
        // relock for the remainder of the function
        JL_LOCK(&cfun_lock);
    } while (jl_atomic_load_acquire(&jl_world_counter) != world); // restart entirely, since jl_world_counter changed thus jl_get_specialization1 might have changed
    // double-check if the values were set on another thread
    size_t last_world_v = jl_atomic_load_relaxed(&cfuncdata->last_world);
    void *f = jl_atomic_load_relaxed(&cfuncdata->fptr);
    if (world == last_world_v) {
        JL_UNLOCK(&cfun_lock);
        return f; // another thread fixed this up while we were away
    }
    int is_opaque_closure = 0;
    jl_abi_t from_abi = { sigt, declrt, specsig, is_opaque_closure };
    if (codeinst == NULL) {
        // Generate an adapter to a dynamic dispatch
        if (cfuncdata->unspecialized == NULL)
            cfuncdata->unspecialized = jl_jit_abi_converter(ct, from_abi, NULL);

        f = cfuncdata->unspecialized;
    } else {
        jl_value_t *astrt = codeinst->rettype;
        if (astrt != (jl_value_t*)jl_bottom_type &&
            jl_type_intersection(astrt, declrt) == jl_bottom_type) {
            // Do not warn if the function never returns since it is
            // occasionally required by the C API (typically error callbacks)
            // even though we're likely to encounter memory errors in that case
            jl_printf(JL_STDERR, "WARNING: cfunction: return type of %s does not match\n", name_from_method_instance((jl_method_instance_t*)mi));
        }
        f = jl_jit_abi_converter(ct, from_abi, codeinst);
    }

    cfuncdata->plast_codeinst = &cfuncdata->last_codeinst;
    cfuncdata->last_codeinst = codeinst;
    jl_atomic_store_release(&cfuncdata->fptr, f);
    jl_atomic_store_release(&cfuncdata->last_world, world);
    JL_UNLOCK(&cfun_lock);
    return f;
}

#if defined(_CPU_WASM_)
// `ccall` and `@cfunction` from interpreted code. wasm checks the exact type
// of every indirect call, and a C function pointer has no environment, so the
// link step generates both directions for the module
// (contrib/wasm-ffi-adapters.mjs): a call adapter for the wasm type of every
// function the module defines, and a pool of callback functions for the type
// of every indirect call its objects make. A type is written as its result
// and then its parameters, with 'v' none, 'i' i32, 'j' i64, 'f' f32, 'd' f64.
// The layout of `jl_ffi_adapters` is the generator's.

typedef uint64_t (*jl_ffi_call_adapter_t)(void *f, const uint64_t *args) JL_CANSAFEPOINT;
typedef struct {
    const char *type;
    jl_ffi_call_adapter_t call;
} jl_ffi_call_t;
typedef struct {
    const char *type;
    void *const *functions; // `nslots` callbacks, the k-th passing slot (pool * nslots + k)
} jl_ffi_callback_pool_t;
typedef struct {
    const jl_ffi_call_t *calls;         // sorted by type as strcmp orders them
    size_t ncalls;
    const jl_ffi_callback_pool_t *pools; // sorted by type as strcmp orders them
    size_t npools;
    size_t nslots;
} jl_ffi_adapters_t;
extern const jl_ffi_adapters_t jl_ffi_adapters __attribute__((weak));

#define JL_FFI_PTR (sizeof(void*) == 8 ? 'j' : 'i')

static const jl_ffi_adapters_t *jl_ffi_linked_adapters(void) JL_NOTSAFEPOINT
{
    return &jl_ffi_adapters == NULL ? NULL : &jl_ffi_adapters;
}

#ifdef _OS_WASI_
typedef struct jl_extra_adapter_t {
    jl_ffi_call_t entry;
    struct jl_extra_adapter_t *next;
} jl_extra_adapter_t;
static jl_extra_adapter_t *jl_extra_adapters;
#endif

static jl_ffi_call_adapter_t jl_ffi_find_adapter(const char *type) JL_NOTSAFEPOINT
{
    const jl_ffi_adapters_t *a = jl_ffi_linked_adapters();
    size_t lo = 0, hi = a ? a->ncalls : 0;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int order = strcmp(type, a->calls[mid].type);
        if (order == 0)
            return a->calls[mid].call;
        if (order < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
#ifdef _OS_WASI_
    for (jl_extra_adapter_t *a = jl_extra_adapters; a; a = a->next)
        if (strcmp(type, a->entry.type) == 0)
            return a->entry.call;
#endif
    return NULL;
}

#ifdef _OS_WASI_
// The loader owns the signature strings for the lifetime of the instance.
int jl_wasi_register_adapter(const char *type, jl_ffi_call_adapter_t call)
{
    if (jl_ffi_find_adapter(type))
        return 1;
    if (!call)
        return 0;
    jl_extra_adapter_t *a = malloc(sizeof(*a));
    if (!a)
        return 0;
    a->entry.type = type;
    a->entry.call = call;
    a->next = jl_extra_adapters;
    jl_extra_adapters = a;
    return 1;
}
#endif

static ssize_t jl_ffi_find_pool(const char *type) JL_NOTSAFEPOINT
{
    const jl_ffi_adapters_t *a = jl_ffi_linked_adapters();
    size_t lo = 0, hi = a ? a->npools : 0;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int order = strcmp(type, a->pools[mid].type);
        if (order == 0)
            return mid;
        if (order < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    return -1;
}

// Types the C ABI passes as a pointer to the Julia object, as in
// _julia_struct_to_llvm: kinds, abstract and union types, arrays, memory and
// objects of opaque layout. Other struct types, mutable or not, are aggregates.
static int jl_interp_ccall_isboxed(jl_value_t *t) JL_NOTSAFEPOINT
{
    if (t == (jl_value_t*)jl_any_type || jl_is_kind(t) || jl_is_uniontype(t) || jl_is_unionall(t))
        return 1;
    if (!jl_is_datatype(t))
        return 0;
    jl_datatype_t *dt = (jl_datatype_t*)t;
    if (jl_is_abstracttype(dt) || jl_is_array_type(dt) || jl_is_genericmemory_type(dt))
        return 1;
    return jl_is_structtype(dt) && dt->layout && jl_is_layout_opaque(dt->layout);
}

static int jl_ffi_julia_value(jl_value_t *t) JL_NOTSAFEPOINT
{
    if (jl_is_uniontype(t))
        return 1;
    return jl_is_structtype(t) && !jl_is_mutable_datatype(t) && !jl_interp_ccall_isboxed(t) &&
           ((jl_datatype_t*)t)->layout && ((jl_datatype_t*)t)->layout->npointers;
}

int jl_wasm_julia_signature(jl_value_t *rt, jl_svec_t *at) JL_NOTSAFEPOINT
{
    if (jl_ffi_julia_value(rt))
        return 1;
    for (size_t i = 0; i < jl_svec_len(at); i++)
        if (jl_ffi_julia_value(jl_svecref(at, i)))
            return 1;
    return 0;
}

// How the wasm C ABI (clang's WebAssemblyABIInfo) passes a value of a Julia type.
enum {
    JL_FFI_IGNORED, // a struct of size 0: no wasm value
    JL_FFI_SCALAR,  // one wasm value: a primitive type, or a struct whose one
                    // non-empty element is a primitive type of the struct's size
    JL_FFI_WIDE,    // a 128-bit scalar: two i64 (low, high) as an argument
    JL_FFI_MEMORY,  // other structs: a pointer to a copy as an argument
    JL_FFI_POINTER, // Ref{T} and objects: a pointer
};
// As a result, WIDE and MEMORY are written through a pointer the caller passes
// before the arguments, and the function returns nothing.
typedef struct {
    int kind;
    char letter;             // of a SCALAR or POINTER
    jl_datatype_t *scalar;   // of a SCALAR or WIDE
    // of a struct whose Julia layout is not C's: the field where they part (-1
    // for the size) and its offset, or the size, in each ((size_t)-1 in C: a
    // field whose own type has no C layout or another one)
    int field;
    size_t julia_at, c_at;
} jl_ffi_class_t;

static const char jl_ffi_layout_differs[] = "its Julia layout is not its C layout";

// The primitive type a struct is passed as, or NULL if it is passed in memory.
static jl_datatype_t *jl_ffi_single_element(jl_datatype_t *dt) JL_NOTSAFEPOINT
{
    size_t size = jl_datatype_size(dt);
    while (!jl_is_primitivetype(dt)) {
        if (!jl_is_structtype(dt) || dt->layout == NULL || dt->layout->npointers != 0)
            return NULL;
        jl_value_t *found = NULL;
        for (size_t i = 0; i < jl_datatype_nfields(dt); i++) {
            if (jl_field_size(dt, i) == 0)
                continue;
            if (found != NULL)
                return NULL;
            found = jl_field_type(dt, i);
        }
        if (found == NULL || !jl_is_datatype(found))
            return NULL;
        dt = (jl_datatype_t*)found;
    }
    return jl_datatype_size(dt) == size ? dt : NULL;
}

// C's size and alignment of the isbits type `dt` on wasm, where a primitive
// type is aligned to its size (Julia aligns one of 16 bytes to 8), a struct to
// its most aligned field, and each field is placed at the next offset of its
// alignment. Returns 0 if a field of `dt` is not where C places it, or `dt` is
// not of C's size, or a field has no C type, and says where in `c`.
static int jl_ffi_c_layout(jl_datatype_t *dt, size_t *size, size_t *align, jl_ffi_class_t *c) JL_NOTSAFEPOINT
{
    c->field = -1;
    c->julia_at = jl_datatype_size(dt);
    c->c_at = (size_t)-1;
    if (jl_is_primitivetype(dt)) {
        size_t sz = jl_datatype_size(dt);
        if (sz != 1 && sz != 2 && sz != 4 && sz != 8 && sz != 16)
            return 0;
        *size = *align = sz;
        return 1;
    }
    if (!jl_is_structtype(dt) || dt->layout == NULL || jl_is_layout_opaque(dt->layout) ||
        dt->layout->npointers != 0)
        return 0;
    // a SIMD vector is aligned to its size, as Julia aligns it
    if (jl_is_tuple_type(dt) && jl_datatype_nfields(dt) > 0 &&
        jl_special_vector_alignment(jl_datatype_nfields(dt), jl_field_type(dt, 0)) != 0) {
        *size = jl_datatype_size(dt);
        *align = jl_datatype_align(dt);
        return 1;
    }
    size_t off = 0, maxalign = 1;
    for (size_t i = 0; i < jl_datatype_nfields(dt); i++) {
        jl_value_t *ft = jl_field_type(dt, i);
        size_t fs = 0, fa = 1;
        jl_ffi_class_t inner;
        c->field = (int)i;
        c->julia_at = jl_field_offset(dt, i);
        c->c_at = (size_t)-1;
        // an inline union has no C type
        if (!jl_is_datatype(ft) || !jl_ffi_c_layout((jl_datatype_t*)ft, &fs, &fa, &inner))
            return 0;
        off = LLT_ALIGN(off, fa);
        c->c_at = off;
        if (off != jl_field_offset(dt, i))
            return 0;
        off += fs;
        if (fa > maxalign)
            maxalign = fa;
    }
    *size = LLT_ALIGN(off, maxalign);
    *align = maxalign;
    c->field = -1;
    c->julia_at = jl_datatype_size(dt);
    c->c_at = *size;
    return *size == jl_datatype_size(dt);
}

// Classify `t`; on failure, return what makes it impossible.
static const char *jl_ffi_classify(jl_value_t *t, jl_ffi_class_t *c) JL_NOTSAFEPOINT
{
    c->scalar = NULL;
    c->letter = JL_FFI_PTR;
    c->field = -1;
    if (jl_is_cpointer_type(t)) {
        // a pointer type, possibly with a free parameter
        c->kind = JL_FFI_SCALAR;
        c->scalar = jl_voidpointer_type;
        return NULL;
    }
    if (jl_is_abstract_ref_type(t) || jl_interp_ccall_isboxed(t) || jl_ffi_julia_value(t)) {
        c->kind = JL_FFI_POINTER;
        return NULL;
    }
    if (!jl_is_datatype(t) || !jl_is_concrete_type(t))
        return "a type whose parameters are not known";
    jl_datatype_t *dt = (jl_datatype_t*)t;
    if (jl_is_structtype(dt) && jl_datatype_size(dt) == 0) {
        c->kind = JL_FFI_IGNORED;
        return NULL;
    }
    jl_datatype_t *s = jl_ffi_single_element(dt);
    if (s == NULL) {
        if (!jl_is_structtype(dt) || dt->layout == NULL || jl_is_layout_opaque(dt->layout))
            return "a type with no C layout";
        if (dt->layout->npointers != 0)
            return "a struct that holds references to Julia objects";
        if (jl_datatype_nfields(dt) > 1 && jl_is_vecelement_type(jl_field_type(dt, 0)))
            return "a SIMD vector";
        // the callee reads and writes the struct as C lays it out
        size_t csize, calign;
        if (!jl_ffi_c_layout(dt, &csize, &calign, c))
            return jl_ffi_layout_differs;
        c->kind = JL_FFI_MEMORY;
        return NULL;
    }
    if (s == jl_float16_type || s == jl_bfloat16_type)
        return "16-bit floating point, which the wasm C ABI does not have";
    c->kind = JL_FFI_SCALAR;
    c->scalar = s;
    size_t sz = jl_datatype_size(s);
    if (s == jl_float32_type)
        c->letter = 'f';
    else if (s == jl_float64_type)
        c->letter = 'd';
    else if (sz == 1 || sz == 2 || sz == 4)
        c->letter = 'i';
    else if (sz == 8)
        c->letter = 'j';
    else if (sz == 16)
        c->kind = JL_FFI_WIDE;
    else
        return "a primitive type of a size the wasm C ABI has no value type for";
    return NULL;
}

static void JL_NORETURN jl_ffi_unsupported(const char *api, const char *what, jl_value_t *t, const char *why,
                                           const jl_ffi_class_t *c)
{
    jl_value_t *u = jl_unwrap_unionall(t);
    const char *name = jl_is_datatype(u) ? jl_symbol_name(((jl_datatype_t*)u)->name->name) : "?";
    if (why == jl_ffi_layout_differs && c != NULL && jl_is_datatype(u)) {
        jl_datatype_t *dt = (jl_datatype_t*)u;
        if (c->field < 0)
            jl_errorf("%s in interpreted code: %s of type %s is not supported: its size is %d bytes in Julia and %d in C",
                      api, what, name, (int)c->julia_at, (int)c->c_at);
        jl_svec_t *names = jl_field_names(dt);
        jl_value_t *fname = (size_t)c->field < jl_svec_len(names) ? jl_svecref(names, c->field) : NULL;
        char index[24];
        snprintf(index, sizeof(index), "%d", c->field + 1);
        const char *field = fname != NULL && jl_is_symbol(fname) ? jl_symbol_name((jl_sym_t*)fname) : index;
        if (c->c_at == (size_t)-1)
            jl_errorf("%s in interpreted code: %s of type %s is not supported: its field %s has a type whose Julia layout is not its C layout",
                      api, what, name, field);
        jl_errorf("%s in interpreted code: %s of type %s is not supported: its field %s is at offset %d in Julia and %d in C",
                  api, what, name, field, (int)c->julia_at, (int)c->c_at);
    }
    jl_errorf("%s in interpreted code: %s of type %s is not supported: %s", api, what, name, why);
}

// Whether a value of primitive type `s` narrower than 32 bits is sign-extended.
// Core.Signed is looked up while boot.jl runs, before jl_signed_type is set.
static int jl_ffi_is_signed(jl_datatype_t *s)
{
    jl_value_t *signed_type = (jl_value_t*)jl_signed_type;
    if (signed_type == NULL)
        signed_type = jl_get_global(jl_core_module, jl_symbol("Signed"));
    return signed_type != NULL && jl_subtype((jl_value_t*)s, signed_type);
}

// Whether the declared type `t` is a C integer type: a primitive Integer type
// (Bool and the C integer types) or an enum. Pointers, Ref, Cstring, structs
// of one integer and floating-point types are not. Core.Integer is looked up
// while boot.jl runs, before Base.
#ifndef _OS_WASI_
static
#endif
int jl_ffi_is_c_integer(jl_value_t *t)
{
    if (!jl_is_primitivetype(t) || jl_is_cpointer_type(t))
        return 0;
    jl_value_t *integer = jl_get_global(jl_core_module, jl_symbol("Integer"));
    if (integer != NULL && jl_subtype(t, integer))
        return 1;
    jl_value_t *enums = jl_base_module ? jl_get_global(jl_base_module, jl_symbol("Enums")) : NULL;
    jl_value_t *en = enums && jl_is_module(enums) ? jl_get_global((jl_module_t*)enums, jl_symbol("Enum")) : NULL;
    return en != NULL && jl_subtype(t, en);
}

// Whether a call declared as `want` may call the function `f` of wasm type
// `sig`: the same type, or one that differs only in
// - a result the call drops;
// - a result the callee does not produce, declared as a C integer type, which
//   reads as zero;
// - a C integer type of the call (`decl`, by position) where the callee's C
//   declaration has a 32- or 64-bit integer: 32-bit values are zero-extended
//   and 64-bit ones truncated, as native 64-bit C ABIs pass them in registers.
// The callee's declaration must identify an integer slot: the wasm type can
// also be a pointer or a lowered aggregate or wide float.
static int jl_ffi_compatible(void *f, const char *sig, const char *want, jl_value_t *const *decl, int dropped)
{
    if (strcmp(sig, want) == 0)
        return 1;
    if (strlen(sig) != strlen(want))
        return 0;
    const char *mask = NULL;
    int looked = 0;
    for (size_t k = 0; want[k]; k++) {
        if (sig[k] == want[k] || (k == 0 && dropped))
            continue;
        if (decl[k] == NULL || !jl_ffi_is_c_integer(decl[k]))
            return 0;
        if (k == 0 && sig[0] == 'v')
            continue;
        if (!strchr("ij", sig[k]) || !strchr("ij", want[k]))
            return 0;
        if (!looked) {
#ifdef _OS_WASI_
            mask = jl_linked_function_pointers(f);
#else
            (void)f;
#endif
            looked = 1;
        }
        if (mask == NULL || mask[k] != 'i')
            return 0;
    }
    return 1;
}

static void JL_NORETURN jl_ffi_no_declaration(const char *what)
{
    jl_errorf("ccall in interpreted code: no C declaration of %s was found when the module was linked, so whether it is variadic is not known and the call cannot be checked", what);
}

// The wasm value of a scalar stored at `p`, extended as the C ABI extends it.
static uint64_t jl_ffi_load_scalar(jl_datatype_t *s, const void *p)
{
    switch (jl_datatype_size(s)) {
    case 1: return jl_ffi_is_signed(s) ? (uint64_t)(int64_t)*(const int8_t*)p : *(const uint8_t*)p;
    case 2: return jl_ffi_is_signed(s) ? (uint64_t)(int64_t)*(const int16_t*)p : *(const uint16_t*)p;
    case 4: return *(const uint32_t*)p;
    default: return *(const uint64_t*)p;
    }
}

static int jl_ffi_is_concrete_immutable(jl_value_t *t) JL_NOTSAFEPOINT
{
    return jl_is_concrete_type(t) && !jl_is_mutable_datatype(t);
}

static int jl_ffi_has_variadic_marker(const char *sig) JL_NOTSAFEPOINT
{
    size_t n = strlen(sig);
    return n > 0 && sig[n - 1] == '.';
}
// The callbacks in use: slot `pool * nslots + k` belongs to the k-th function
// of a pool. `types` is (rt, at...), rooted globally; `f` is rooted by
// `owner`, the CFunction the callback was made for, or globally for a
// permanent callback (owner NULL), which serves every request for the same
// callable and types.
typedef struct {
    jl_value_t *f;
    jl_svec_t *types;
    jl_value_t *owner;
    int used;
    int managed;
} jl_ffi_slot_t;
static jl_ffi_slot_t *jl_ffi_slots;
static uv_mutex_t jl_ffi_lock;

static size_t jl_ffi_nslots_total(void) JL_NOTSAFEPOINT
{
    const jl_ffi_adapters_t *a = jl_ffi_linked_adapters();
    return a ? a->npools * a->nslots : 0;
}

// The wasm type of the callback function at `f`, or NULL if `f` is none.
static const char *jl_ffi_callback_signature(void *f, size_t *slot) JL_NOTSAFEPOINT
{
    const jl_ffi_adapters_t *a = jl_ffi_linked_adapters();
    for (size_t p = 0; a && p < a->npools; p++) {
        for (size_t k = 0; k < a->nslots; k++) {
            if (a->pools[p].functions[k] == f) {
                if (slot != NULL)
                    *slot = p * a->nslots + k;
                return a->pools[p].type;
            }
        }
    }
    return NULL;
}

// Julia-only handles start above the largest possible wasm function table.
static size_t jl_ffi_julia_slots;

static jl_value_t *jl_ffi_invoke_julia(void *ptr, jl_value_t *rt, jl_svec_t *at, jl_value_t **args)
{
    if (ptr == NULL)
        jl_throw(jl_undefref_exception);
    size_t index = (uintptr_t)ptr - JL_WASM_MAX_TABLE_SIZE;
    if (index < jl_ffi_julia_slots)
        index += jl_ffi_nslots_total();
    else if (!jl_ffi_slots || !jl_ffi_callback_signature(ptr, &index))
        jl_error("ccall: a signature containing Julia references requires a Julia callback");
    jl_ffi_slot_t slot = jl_ffi_slots[index];
    if (!slot.used || !slot.managed)
        jl_error("ccall: expected a live Julia callback");
    size_t n = jl_svec_len(at);
    if (n + 1 != jl_svec_len(slot.types) || !jl_egal(rt, jl_svecref(slot.types, 0)))
        jl_error("ccall: Julia callback signature mismatch");
    jl_task_t *ct = jl_current_task;
    jl_check_stack_limit(ct->ptls);
    // The caller roots the boxes and Ref owners until return. The callback
    // frame roots the callable and unpacked arguments across allocation and GC.
    jl_value_t **argv;
    JL_GC_PUSHARGS(argv, n + 1);
    argv[0] = slot.f;
    for (size_t i = 0; i < n; i++) {
        jl_value_t *t = jl_svecref(slot.types, i + 1);
        jl_value_t *from = jl_svecref(at, i);
        jl_value_t *v = args[i];
        if (jl_is_abstract_ref_type(t)) {
            jl_value_t *el = jl_tparam0(t);
            if (from == (jl_value_t*)jl_any_type && el != from && !jl_ffi_is_concrete_immutable(el)) {
                if (!jl_isa(v, el))
                    jl_type_error("cfunction", el, v);
            }
            else {
                if ((!jl_egal(t, from) && !jl_is_cpointer_type(from)) || !jl_is_cpointer(v))
                    jl_error("ccall: Julia callback expects a reference");
                void *p = jl_unbox_voidpointer(v);
                if (p == NULL)
                    jl_throw(jl_undefref_exception);
                if (el == (jl_value_t*)jl_any_type)
                    v = *(jl_value_t**)p;
                else
                    v = jl_ffi_is_concrete_immutable(el) ? jl_new_bits(el, p) : (jl_value_t*)p;
                if (v == NULL)
                    jl_throw(jl_undefref_exception);
            }
        }
        else {
            if (!jl_egal(t, from))
                jl_error("ccall: Julia callback argument type mismatch");
            if (!jl_isa(v, t))
                jl_type_error("ccall argument", t, v);
        }
        argv[i + 1] = v;
    }
    size_t age = ct->world_age;
    ct->world_age = jl_atomic_load_acquire(&jl_world_counter);
    jl_value_t *result = jl_apply(argv, n + 1);
    ct->world_age = age;
    argv[0] = result;
    jl_value_t *declared = jl_is_abstract_ref_type(rt) ? jl_tparam0(rt) : rt;
    if (!jl_isa(result, declared))
        jl_type_error("cfunction", declared, result);
    JL_GC_POP();
    return result;
}

// The name a foreigncall target refers to, or NULL for a pointer target.
static const char *jl_interp_ccall_name(jl_value_t *target)
{
    if (jl_is_tuple(target) && jl_nfields(target) >= 1)
        target = jl_fieldref_noalloc(target, 0);
    if (jl_is_symbol(target))
        return jl_symbol_name((jl_sym_t*)target);
    if (jl_is_string(target))
        return jl_string_data(target);
    return NULL;
}

// The function a foreigncall target refers to and its wasm type. A named
// target is found as jl_lazy_load_and_lookup finds it, and its address, kind
// and type are read from the same entry; a pointer target must be a function
// of a linked library or a callback. A call whose type cannot be checked is an
// error.
static void *jl_interp_ccall_resolve(jl_value_t *target, const char *name, const char **sig)
{
#ifdef _OS_WASI_
    if (name == NULL) {
        if (!jl_is_cpointer(target))
            jl_type_error("ccall", (jl_value_t*)jl_voidpointer_type, target);
        void *f = jl_unbox_voidpointer(target);
        if (f == NULL)
            jl_throw(jl_undefref_exception);
        *sig = jl_wasm_function_signature(f);
        if (*sig == NULL)
            jl_errorf("ccall in interpreted code: the function pointer %p is not a function of a linked library, a callback or a @cfunction, so the call cannot be checked", f);
        return f;
    }
    jl_value_t *lib_val = jl_is_tuple(target) && jl_nfields(target) == 2 ? jl_fieldref_noalloc(target, 1) : NULL;
    void *handle;
    JL_GC_PUSH1(&lib_val);
    if (lib_val == NULL)
        handle = jl_get_library(jl_dlfind(name));
    else if (jl_is_symbol(lib_val))
        handle = jl_get_library(jl_symbol_name((jl_sym_t*)lib_val));
    else if (jl_is_string(lib_val))
        handle = jl_get_library(jl_string_data(lib_val));
    else if (jl_libdl_dlopen_func != NULL)
        handle = jl_unbox_voidpointer(jl_apply_generic(jl_libdl_dlopen_func, &lib_val, 1));
    else
        jl_type_error("cglobal/ccall", (jl_value_t*)jl_symbol_type, lib_val);
    JL_GC_POP();
    jl_static_symbol_info_t info;
    if (!jl_dlsym_info(handle, name, &info)) {
        void *p;
        jl_dlsym(handle, name, &p, 1, 1);
        jl_errorf("could not load symbol \"%s\"", name);
    }
    if (!info.is_function)
        jl_errorf("ccall: %s is data, not a function", name);
    if (info.signature == NULL)
        jl_errorf("ccall in interpreted code: the wasm type of %s is not known, so the call cannot be checked", name);
    if (info.address == NULL)
        jl_throw(jl_undefref_exception);
    *sig = info.signature;
    return info.address;
#else
    (void)target; (void)sig;
    jl_errorf("ccall in interpreted code: the wasm type of %s is not known, so the call cannot be checked",
              name ? name : "a function pointer");
#endif
}

#ifdef _OS_WASI_
// Whether a call of the wasm type `call` (wasm_call_type in src/ccall.cpp) is
// a call of a function of the type `signature` (a descriptor entry): the same
// letters, or, for a function whose C declaration is unknown ('?'), whose
// variadic marker is unknown too, the same wasm values.
JL_DLLEXPORT int jl_wasm_ccall_type_matches(const char *signature, const char *call) JL_NOTSAFEPOINT
{
    size_t n = strlen(signature), m = strlen(call);
    if (strchr(call, '?') != NULL)
        return 0;
    if (n == 0 || signature[n - 1] != '?')
        return strcmp(signature, call) == 0;
    n--;
    if (m > 0 && call[m - 1] == '.') {
        const char ptr = sizeof(void*) == 8 ? 'j' : 'i';
        return n == m && strncmp(signature, call, m - 1) == 0 && signature[m - 1] == ptr;
    }
    return n == m && strncmp(signature, call, n) == 0;
}

// The @cfunction wrappers of generated code, with their wasm types
// (jl_wasm_register_function). Table slots are never reused, so an entry stays
// true for the life of the module.
static htable_t jl_wasm_registered;
static uv_mutex_t jl_wasm_registered_lock;
static int jl_wasm_registered_init;

JL_DLLEXPORT void jl_wasm_register_function(void *f, const char *sig) JL_NOTSAFEPOINT
{
    if (!jl_wasm_registered_init) {
        uv_mutex_init(&jl_wasm_registered_lock);
        htable_new(&jl_wasm_registered, 0);
        jl_wasm_registered_init = 1;
    }
    uv_mutex_lock(&jl_wasm_registered_lock);
    void **bp = ptrhash_bp(&jl_wasm_registered, f);
    if (*bp == HT_NOTFOUND)
        *bp = strdup(sig);
    uv_mutex_unlock(&jl_wasm_registered_lock);
}

// The wasm type of the function at `f`: a function of a linked library, a
// callback of the pools or a registered @cfunction wrapper; NULL for another.
const char *jl_wasm_function_signature(void *f) JL_NOTSAFEPOINT
{
    const char *sig = jl_linked_function_signature(f);
    if (sig == NULL)
        sig = jl_ffi_callback_signature(f, NULL);
    if (sig == NULL && jl_wasm_registered_init) {
        uv_mutex_lock(&jl_wasm_registered_lock);
        void *v = ptrhash_get(&jl_wasm_registered, f);
        uv_mutex_unlock(&jl_wasm_registered_lock);
        sig = v == HT_NOTFOUND ? NULL : (const char*)v;
    }
    return sig;
}

// The callees already checked, by callee and call type: a call type is a string
// of the code that checks it, and the result for the pair does not change.
#define JL_WASM_CHECKED 256
static struct { void *f; const char *call; int mode; } jl_wasm_checked[JL_WASM_CHECKED];

// Called before a call of the function `f`, named `name` (NULL for a pointer),
// with the wasm type `call` (wasm_call_type in src/ccall.cpp): `f` must be a
// function whose wasm type is known (jl_wasm_function_signature) and the
// call's, since a call of another type traps. If `drops` (the call has no
// result) and `f` has the call's parameters and a scalar result, returns the
// letter of that result, with which the caller calls `f` and drops the result;
// otherwise 0.
JL_DLLEXPORT int jl_wasm_ccall_check(void *f, const char *call, int drops, const char *name)
{
    if (f == NULL)
        jl_throw(jl_undefref_exception);
    uintptr_t h = ((uintptr_t)f * 0x9E3779B1u) ^ ((uintptr_t)call >> 3);
    size_t slot = (h ^ (h >> 16)) % JL_WASM_CHECKED;
    if (jl_wasm_checked[slot].f == f && jl_wasm_checked[slot].call == call)
        return jl_wasm_checked[slot].mode;
    const char *sig = jl_wasm_function_signature(f);
    if (sig == NULL && name != NULL) {
        // As when the code generator finds the name (wasm_ccall_type in
        // src/ccall.cpp): a function whose wasm type is not recorded is called
        // as declared.
        jl_static_symbol_info_t info;
        if (jl_static_symbol_find(NULL, name, &info) && info.address == f) {
            if (!info.is_function)
                jl_errorf("ccall: %s is data, not a function", name);
            return 0;
        }
        jl_errorf("ccall: the wasm type of %s is not known, so the call cannot be checked", name);
    }
    if (sig == NULL)
        jl_errorf("ccall: the function pointer %p is not a function of a linked library, a callback or a @cfunction, so the call cannot be checked", f);
    int mode = 0;
    if (!jl_wasm_ccall_type_matches(sig, call)) {
        size_t n = strlen(sig);
        if (drops && call[0] == 'v' && n > 0 && strchr("ijfd", sig[0]) != NULL && sig[n - 1] != '.') {
            char *alt = (char*)alloca(n + 1);
            memcpy(alt, sig, n + 1);
            alt[0] = 'v';
            if (jl_wasm_ccall_type_matches(alt, call))
                mode = sig[0];
        }
        if (mode == 0 && name != NULL)
            jl_errorf("ccall: %s has the wasm type %s, the call has %s", name, sig, call);
        if (mode == 0)
            jl_errorf("ccall: the function pointer %p has the wasm type %s, the call has %s", f, sig, call);
    }
    jl_wasm_checked[slot].f = f;
    jl_wasm_checked[slot].call = call;
    jl_wasm_checked[slot].mode = mode;
    return mode;
}

// The call type and its declared kinds are immutable strings in emitted code.
static struct {
    void *f;
    const char *call, *kinds;
    jl_wasm_ccall_adapter_t adapter;
} jl_wasm_adapters_checked[JL_WASM_CHECKED];

static int jl_ffi_has_runtime_prototype(void *f) JL_NOTSAFEPOINT;

static int jl_wasm_ccall_compatible(void *f, const char *sig, const char *call, const char *kinds)
{
    size_t n = strlen(sig);
    if (n != strlen(call))
        return 0;
    const char *mask = NULL;
    for (size_t k = 0; k < n; k++) {
        if (sig[k] == call[k])
            continue;
        if (k == 0 && kinds[k] == 'd' && strchr("ijfd", sig[k]))
            continue;
        if (jl_ffi_has_runtime_prototype(f))
            return 0;
        if (k == 0 && kinds[k] == 'i' && sig[k] == 'v')
            continue;
        if (kinds[k] != 'i' || !strchr("ij", sig[k]) || !strchr("ij", call[k]))
            return 0;
        if (mask == NULL)
            mask = jl_linked_function_pointers(f);
        if (mask == NULL || mask[k] != 'i')
            return 0;
    }
    return 1;
}

// Exact calls use their declared type. Compatible mismatches use the linked
// adapter for the callee's type, with the same slots as interpreted ccall.
JL_DLLEXPORT jl_wasm_ccall_adapter_t jl_wasm_ccall_adapter(void *f, const char *call, const char *kinds, const char *name)
{
    if (f == NULL)
        jl_throw(jl_undefref_exception);
    uintptr_t h = ((uintptr_t)f * 0x9E3779B1u) ^ ((uintptr_t)call >> 3) ^ ((uintptr_t)kinds >> 3);
    size_t slot = (h ^ (h >> 16)) % JL_WASM_CHECKED;
    if (jl_wasm_adapters_checked[slot].f == f && jl_wasm_adapters_checked[slot].call == call && jl_wasm_adapters_checked[slot].kinds == kinds)
        return jl_wasm_adapters_checked[slot].adapter;
    const char *sig = jl_wasm_function_signature(f);
    if (sig == NULL && name != NULL) {
        jl_static_symbol_info_t info;
        if (jl_static_symbol_find(NULL, name, &info) && info.address == f) {
            if (!info.is_function)
                jl_errorf("ccall: %s is data, not a function", name);
            return NULL;
        }
        jl_errorf("ccall: the wasm type of %s is not known, so the call cannot be checked", name);
    }
    if (sig == NULL)
        jl_errorf("ccall: the function pointer %p is not a function of a linked library, a callback or a @cfunction, so the call cannot be checked", f);
    jl_wasm_ccall_adapter_t adapter = NULL;
    if (!jl_wasm_ccall_type_matches(sig, call)) {
        const char *what = name ? name : "a function pointer";
        size_t n = strlen(sig);
        if (kinds[0] == 'd' && n > 0 && sig[n - 1] == '?')
            jl_ffi_no_declaration(what);
        if (!jl_wasm_ccall_compatible(f, sig, call, kinds))
            jl_errorf("ccall: %s has the wasm type %s, the call has %s", what, sig, call);
        const char *key = sig;
        if (sig[n - 1] == '.') {
            char *fixed = (char*)alloca(n + 1);
            memcpy(fixed, sig, n + 1);
            fixed[n - 1] = JL_FFI_PTR;
            key = fixed;
        }
        adapter = jl_ffi_find_adapter(key);
        if (adapter == NULL)
            jl_errorf("ccall: no adapter of wasm type %s is linked into the module, so %s cannot be called", key, what);
    }
    jl_wasm_adapters_checked[slot].f = f;
    jl_wasm_adapters_checked[slot].call = call;
    jl_wasm_adapters_checked[slot].kinds = kinds;
    jl_wasm_adapters_checked[slot].adapter = adapter;
    return adapter;
}
#endif

// The scratch memory of a call (the wasm values, copies of structs, the result
// and the variable-argument buffer) is on the stack up to this many bytes, and
// a rooted Julia object beyond.
#define JL_FFI_STACK_SCRATCH 1024

static size_t jl_ffi_add(size_t a, size_t b)
{
    size_t r;
    if (__builtin_add_overflow(a, b, &r))
        jl_error("ccall in interpreted code: the arguments of the call do not fit in memory");
    return r;
}

static size_t jl_ffi_align16(size_t n)
{
    return jl_ffi_add(n, 15) & ~(size_t)15;
}

// Append the wasm value(s) of argument `v` of declared type `t` (classified as
// `c`) to `a` and their letters to `want`. A struct passed in memory is copied
// to `*mem`, which moves past it.
static void jl_ffi_push_arg(const jl_ffi_class_t *c, jl_value_t *t, jl_value_t *v, uint64_t *a, size_t *na,
                            char *want, size_t *nw, char **mem)
{
    if (c->kind == JL_FFI_POINTER) {
        if (jl_is_abstract_ref_type(t)) {
            // the lowered argument of a Ref{T} parameter is the Ptr unsafe_convert made
            if (!jl_is_cpointer(v))
                jl_type_error("ccall argument", (jl_value_t*)jl_voidpointer_type, v);
            a[(*na)++] = (uint64_t)(uintptr_t)jl_unbox_voidpointer(v);
        }
        else {
            if (!jl_has_free_typevars(t) && !jl_isa(v, t))
                jl_type_error("ccall argument", t, v);
            a[(*na)++] = (uint64_t)(uintptr_t)v;
        }
        want[(*nw)++] = JL_FFI_PTR;
        return;
    }
    if (jl_is_cpointer_type(t) && jl_has_free_typevars(t) ? !jl_is_cpointer(v) : !jl_isa(v, t))
        jl_type_error("ccall argument", t, v);
    if (c->kind == JL_FFI_SCALAR) {
        a[(*na)++] = jl_ffi_load_scalar(c->scalar, jl_data_ptr(v));
        want[(*nw)++] = c->letter;
    }
    else if (c->kind == JL_FFI_WIDE) {
        memcpy(&a[*na], jl_data_ptr(v), 16);
        *na += 2;
        want[(*nw)++] = 'j';
        want[(*nw)++] = 'j';
    }
    else if (c->kind == JL_FFI_MEMORY) {
        size_t sz = jl_datatype_size(t);
        memcpy(*mem, jl_data_ptr(v), sz);
        a[(*na)++] = (uint64_t)(uintptr_t)*mem;
        *mem += jl_ffi_align16(sz);
        want[(*nw)++] = JL_FFI_PTR;
    }
}

// The wasm values, letters and copied bytes an argument of class `c` and type
// `t` takes.
static void jl_ffi_count_arg(const jl_ffi_class_t *c, jl_value_t *t, size_t *nwords, size_t *mem)
{
    if (c->kind == JL_FFI_IGNORED)
        return;
    *nwords = jl_ffi_add(*nwords, c->kind == JL_FFI_WIDE ? 2 : 1);
    if (c->kind == JL_FFI_MEMORY)
        *mem = jl_ffi_add(*mem, jl_ffi_align16(jl_datatype_size(t)));
}

// The size and alignment of variable argument `v` of type `t` in the buffer
// the wasm C ABI passes them in: each at least 4 bytes and 4-aligned, integers
// narrower than int promoted to int, a struct passed in memory as a pointer
// to a copy, a struct of one scalar as that scalar without promotion.
static void jl_ffi_vararg_layout(const jl_ffi_class_t *c, jl_value_t *t, const char *what, size_t *size, size_t *align)
{
    switch (c->kind) {
    case JL_FFI_IGNORED:
        *size = 0; *align = 1;
        return;
    case JL_FFI_POINTER:
    case JL_FFI_MEMORY:
        *size = *align = sizeof(void*);
        return;
    case JL_FFI_WIDE:
        *size = *align = 16;
        return;
    default:
        if (c->scalar == jl_float32_type && jl_is_primitivetype(t))
            jl_errorf("ccall in interpreted code: %s passes a Float32 among variable arguments, which C receives as double: declare it Cdouble", what);
        *size = jl_datatype_size(c->scalar) < 4 ? 4 : jl_datatype_size(c->scalar);
        *align = jl_datatype_align(c->scalar) < 4 ? 4 : jl_datatype_align(c->scalar);
        return;
    }
}

// Runtime functions whose parameters include Julia objects that their wasm
// type shows only as pointers, called by Base and the compiler. `kinds` is the
// C prototype: 'a' an object (declared Any), 'i' int32_t, 'u' size_t (UInt),
// 'w' uint32_t, 'd' double; the declaration must match it. They allocate, so
// they are not called gc_safe.
JL_DLLEXPORT void jl_fill_codeinst(jl_code_instance_t *codeinst, jl_value_t *rettype, jl_value_t *exctype,
        jl_value_t *inferred_const, jl_value_t *inferred, int32_t const_flags, size_t min_world,
        size_t max_world, uint32_t effects, jl_value_t *analysis_results, double time_infer_total,
        double time_infer_cache_saved, double time_infer_self, jl_debuginfo_t *di, jl_svec_t *edges);
JL_DLLEXPORT jl_opaque_closure_t *jl_new_opaque_closure_from_code_info(jl_tupletype_t *argt,
        jl_value_t *rt_lb, jl_value_t *rt_ub, jl_module_t *mod, jl_code_info_t *ci, int lineno,
        jl_value_t *file, int nargs, int isva, jl_value_t *env, int do_compile, int isinferred);
typedef struct {
    void *function;
    const char *kinds;
    int returns_object;
} jl_ffi_runtime_call_t;
static const jl_ffi_runtime_call_t jl_ffi_runtime_calls[] = {
    {(void*)&jl_fill_codeinst, "aaaaaiuuwadddaa", 0},
    {(void*)&jl_new_codeinst, "aaaaaaiuuwaaa", 1},
    {(void*)&jl_new_opaque_closure_from_code_info, "aaaaaiaiiaii", 1},
};

#ifdef _OS_WASI_
static int jl_ffi_has_runtime_prototype(void *f) JL_NOTSAFEPOINT
{
    for (size_t k = 0; k < sizeof(jl_ffi_runtime_calls) / sizeof(jl_ffi_runtime_calls[0]); k++) {
        if (jl_ffi_runtime_calls[k].function == f)
            return 1;
    }
    return 0;
}
#endif

static jl_datatype_t *jl_ffi_runtime_kind_type(char kind) JL_NOTSAFEPOINT
{
    switch (kind) {
    case 'i': return jl_int32_type;
    case 'u': return jl_ulong_type;
    case 'w': return jl_uint32_type;
    case 'd': return jl_float64_type;
    default: return NULL;
    }
}

static void jl_ffi_check_runtime_call(void *f, const char *name, jl_value_t *rt, jl_value_t *at, int gc_safe,
                                      jl_value_t **args)
{
    const jl_ffi_runtime_call_t *d = NULL;
    for (size_t k = 0; k < sizeof(jl_ffi_runtime_calls) / sizeof(jl_ffi_runtime_calls[0]); k++) {
        if (jl_ffi_runtime_calls[k].function == f)
            d = &jl_ffi_runtime_calls[k];
    }
    if (d == NULL)
        return;
    if (gc_safe)
        jl_errorf("ccall: %s is a Julia runtime function and cannot be called gc_safe", name);
    if (rt != (jl_value_t*)jl_nothing_type) {
        int takes_object = jl_is_abstract_ref_type(rt) || jl_interp_ccall_isboxed(rt);
        if (!d->returns_object || !takes_object)
            jl_errorf("ccall: %s returns %s, which the declared result type does not take", name,
                      d->returns_object ? "an object" : "nothing");
    }
    size_t n = jl_svec_len(at);
    if (strlen(d->kinds) != n)
        jl_errorf("ccall: %s takes %d arguments, the call has %d", name, (int)strlen(d->kinds), (int)n);
    for (size_t i = 0; i < n; i++) {
        jl_datatype_t *t = jl_ffi_runtime_kind_type(d->kinds[i]);
        jl_value_t *ti = jl_svecref(at, i);
        int ok = t == NULL ? ti == (jl_value_t*)jl_any_type
                           : ti == (jl_value_t*)t && jl_typeis(args[i], t);
        if (!ok)
            jl_errorf("ccall: argument %d of %s does not have the type of its C parameter", (int)i + 1, name);
    }
}

// llvm.fmuladd permits a separate multiply and add. Only homogeneous VecElement
// tuples have the contiguous lane layout of the corresponding LLVM vector.
static jl_value_t *jl_interp_fmuladd(jl_value_t *target, jl_value_t *rt, jl_value_t *at, jl_value_t **args)
{
    if (!jl_is_string(target) && !jl_is_symbol(target))
        return NULL;
    if (jl_svec_len(at) != 3 || !jl_is_concrete_type(rt))
        return NULL;
    jl_datatype_t *dt = (jl_datatype_t*)rt;
    int vector = jl_is_tuple_type(dt);
    jl_value_t *scalar = jl_is_vecelement_type(rt) ? jl_tparam0(rt) : rt;
    size_t n = 1;
    if (vector) {
        n = jl_datatype_nfields(dt);
        if (!n)
            return NULL;
        jl_value_t *elem = jl_field_type(dt, 0);
        if (!jl_is_vecelement_type(elem))
            return NULL;
        for (size_t i = 1; i < n; i++)
            if (jl_field_type(dt, i) != elem)
                return NULL;
        scalar = jl_tparam0(elem);
    }
    const char *suffix;
    if (scalar == (jl_value_t*)jl_float32_type)
        suffix = "f32";
    else if (scalar == (jl_value_t*)jl_float64_type)
        suffix = "f64";
    else if (scalar == (jl_value_t*)jl_float16_type)
        suffix = "f16";
    else if (scalar == (jl_value_t*)jl_bfloat16_type)
        suffix = "bf16";
    else
        return NULL;
    for (size_t i = 0; i < 3; i++) {
        jl_value_t *t = jl_svecref(at, i);
        if (!jl_typeis(args[i], t))
            return NULL;
        // A scalar VecElement lowers to its field type, unlike a one-lane vector.
        if (!vector && jl_is_vecelement_type(t))
            t = jl_tparam0(t);
        if (t != (vector ? rt : scalar))
            return NULL;
    }
    const char *name = jl_interp_ccall_name(target);
    if (jl_is_string(target) && jl_string_len(target) != strlen(name))
        return NULL;
    if (strcmp(name, "llvm.fmuladd")) {
        char expected[48];
        if (vector)
            snprintf(expected, sizeof(expected), "llvm.fmuladd.v%zu%s", n, suffix);
        else
            snprintf(expected, sizeof(expected), "llvm.fmuladd.%s", suffix);
        if (strcmp(name, expected))
            return NULL;
    }
    if (scalar == (jl_value_t*)jl_float16_type || scalar == (jl_value_t*)jl_bfloat16_type)
        jl_error("the interpreter supports llvm.fmuladd only for Float32 and Float64 scalars and vectors");
    jl_value_t *result = jl_new_struct_uninit(dt);
    if (scalar == (jl_value_t*)jl_float32_type) {
        const float *a = (float*)args[0], *b = (float*)args[1], *c = (float*)args[2];
        for (size_t i = 0; i < n; i++)
            ((float*)result)[i] = a[i] * b[i] + c[i];
    }
    else {
        const double *a = (double*)args[0], *b = (double*)args[1], *c = (double*)args[2];
        for (size_t i = 0; i < n; i++)
            ((double*)result)[i] = a[i] * b[i] + c[i];
    }
    return result;
}

jl_value_t *jl_interpret_foreigncall(jl_value_t *target, jl_value_t *rt, jl_value_t *at, size_t nreq,
                                     jl_value_t *cc, jl_value_t **args, size_t nargs)
{
    JL_TYPECHK(ccall, simplevector, at);
    size_t ncargs = jl_svec_len((jl_svec_t*)at);
    if (nargs < ncargs)
        jl_error("ccall: too few arguments");
    if (nreq > ncargs)
        jl_error("ccall: more required arguments than arguments");
    jl_sym_t *cc_sym = jl_is_tuple(cc) ? (jl_sym_t*)jl_get_nth_field_noalloc(cc, 0) : (jl_sym_t*)cc;
    // cc is a symbol or (cc, effects, gc_safe), whose last two fields are
    // stored inline
    int gc_safe = jl_is_tuple(cc) && jl_unbox_bool(jl_get_nth_field_checked(cc, 2));
    if (cc_sym == jl_symbol("llvmcall")) {
        if (!gc_safe && !nreq) {
            jl_value_t *result = jl_interp_fmuladd(target, rt, at, args);
            if (result)
                return result;
        }
        jl_error("`llvmcall` requires the compiler");
    }
    if (cc_sym != jl_symbol("ccall") && cc_sym != jl_symbol("cdecl"))
        jl_errorf("ccall in interpreted code: calling convention %s is not supported",
                  jl_is_symbol(cc_sym) ? jl_symbol_name(cc_sym) : "?");
    if (jl_wasm_julia_signature(rt, (jl_svec_t*)at)) {
        if (gc_safe || nreq || !jl_is_cpointer(target))
            jl_error("ccall: a signature containing Julia references requires a fixed Julia callback");
        return jl_wasm_call_julia(jl_unbox_voidpointer(target), rt, (jl_svec_t*)at, args, NULL, NULL);
    }
    const char *name = jl_interp_ccall_name(target);
    const char *what = name ? name : "a function pointer";
    // No function type of more parameters than engines accept can exist, so the
    // call is refused before the callee is looked up. The count is exact unless
    // the callee turns out to be variadic, which adds one.
    size_t nmin = 0, nmin_mem = 0;
    jl_ffi_class_t rmin;
    if (rt != (jl_value_t*)jl_nothing_type && rt != (jl_value_t*)jl_bottom_type &&
        jl_ffi_classify(rt, &rmin) == NULL && (rmin.kind == JL_FFI_WIDE || rmin.kind == JL_FFI_MEMORY))
        nmin = 1;
    for (size_t i = 0; i < (nreq != 0 ? nreq : ncargs); i++) {
        jl_ffi_class_t c;
        jl_value_t *t = jl_svecref(at, i);
        if (jl_ffi_classify(t, &c) == NULL)
            jl_ffi_count_arg(&c, t, &nmin, &nmin_mem);
    }
    if (nreq != 0 && nreq < ncargs)
        nmin = jl_ffi_add(nmin, 1);
    if (nmin > JL_WASM_MAX_FUNCTION_PARAMS)
        jl_errorf("ccall: the call to %s takes %zu WebAssembly parameters, but WebAssembly engines accept at most %d",
                  what, nmin, JL_WASM_MAX_FUNCTION_PARAMS);
    const char *sig;
    void *f = jl_interp_ccall_resolve(target, name, &sig);
    size_t siglen = strlen(sig);
    if (siglen == 0)
        jl_errorf("ccall in interpreted code: the wasm type of %s is not known, so the call cannot be checked", what);
    if (sig[siglen - 1] == '?')
        jl_ffi_no_declaration(what);
    jl_ffi_check_runtime_call(f, what, rt, at, gc_safe, args);
    // nreq is 0 for a fixed-arity call, else the number of fixed arguments.
    // Base declares some fixed-arity callees with nreq == ncargs; such a call
    // is variadic only if the callee is.
    int variadic = nreq != 0 && (nreq < ncargs || jl_ffi_has_variadic_marker(sig));
    size_t nfixed = variadic ? nreq : ncargs;

    // First the sizes, with every type classified: the wasm values of the call
    // (an optional result pointer, the fixed arguments, a 128-bit one taking two,
    // the optional variable-argument buffer), the buffer, and the copies.
    jl_ffi_class_t rc, c;
    rc.kind = JL_FFI_IGNORED;
    int declared_void = rt == (jl_value_t*)jl_nothing_type || rt == (jl_value_t*)jl_bottom_type;
    size_t nwords = 0, mem = 0, vbuf = 0;
    if (!declared_void) {
        const char *why = jl_ffi_classify(rt, &rc);
        if (why)
            jl_ffi_unsupported("ccall", "a result", rt, why, &rc);
        if (rc.kind == JL_FFI_WIDE || rc.kind == JL_FFI_MEMORY) {
            nwords = 1;
            mem = jl_ffi_align16(jl_datatype_size(rt));
        }
    }
    for (size_t i = 0; i < ncargs; i++) {
        jl_value_t *t = jl_svecref(at, i);
        const char *why = jl_ffi_classify(t, &c);
        if (why)
            jl_ffi_unsupported("ccall", i < nfixed ? "an argument" : "a variable argument", t, why, &c);
        if (i < nfixed) {
            jl_ffi_count_arg(&c, t, &nwords, &mem);
            continue;
        }
        size_t size, align;
        jl_ffi_vararg_layout(&c, t, what, &size, &align);
        vbuf = jl_ffi_add(LLT_ALIGN(vbuf, align), size);
        if (c.kind == JL_FFI_MEMORY)
            mem = jl_ffi_add(mem, jl_ffi_align16(jl_datatype_size(t)));
    }
    if (variadic)
        nwords = jl_ffi_add(nwords, 1);
    if (nwords > JL_WASM_MAX_FUNCTION_PARAMS)
        jl_errorf("ccall: the call to %s takes %zu WebAssembly parameters, but WebAssembly engines accept at most %d",
                  what, nwords, JL_WASM_MAX_FUNCTION_PARAMS);
    // letters: the result, at most two per value, the terminator
    size_t nletters = jl_ffi_add(nwords, 3);
    if (nwords > SIZE_MAX / 8)
        jl_error("ccall in interpreted code: the arguments of the call do not fit in memory");
    size_t total = jl_ffi_align16(nwords * 8);
    total = jl_ffi_add(total, jl_ffi_align16(nletters * sizeof(jl_value_t*)));
    total = jl_ffi_add(total, jl_ffi_align16(vbuf));
    total = jl_ffi_add(total, mem);
    total = jl_ffi_add(total, nletters);
    total = jl_ffi_add(total, jl_ffi_add(siglen, 1));
    total = jl_ffi_add(total, 16);

    jl_value_t *heap = NULL, *result = NULL;
    JL_GC_PUSH2(&heap, &result);
    char *scratch;
    if (total <= JL_FFI_STACK_SCRATCH) {
        jl_check_stack_limit(jl_current_task->ptls);
        scratch = (char*)alloca(total);
    }
    else {
        heap = jl_alloc_string(total);
        scratch = jl_string_data(heap);
    }
    scratch = (char*)LLT_ALIGN((uintptr_t)scratch, 16);
    uint64_t *a = (uint64_t*)scratch;
    // the declared type of each value of the call that is a scalar
    jl_value_t **decl = (jl_value_t**)(scratch + jl_ffi_align16(nwords * 8));
    char *buf = (char*)decl + jl_ffi_align16(nletters * sizeof(jl_value_t*));
    char *copies = buf + jl_ffi_align16(vbuf);
    char *want = copies + mem;
    char *key = want + nletters;
    memset(decl, 0, nletters * sizeof(jl_value_t*));
    memset(buf, 0, vbuf);

    size_t na = 0, nw = 0;
    void *sret = NULL;
    int boxed_result = 0;
    if (declared_void) {
        want[nw++] = 'v';
    }
    else if (rc.kind == JL_FFI_POINTER) {
        boxed_result = 1;
        want[nw++] = JL_FFI_PTR;
    }
    else if (rc.kind == JL_FFI_SCALAR) {
        decl[nw] = rt;
        want[nw++] = rc.letter;
    }
    else {
        want[nw++] = 'v';
        if (rc.kind != JL_FFI_IGNORED) {
            sret = copies;
            copies += jl_ffi_align16(jl_datatype_size(rt));
            a[na++] = (uint64_t)(uintptr_t)sret;
            want[nw++] = JL_FFI_PTR;
        }
    }
    size_t offset = 0;
    for (size_t i = 0; i < ncargs; i++) {
        jl_value_t *t = jl_svecref(at, i);
        jl_ffi_classify(t, &c);
        if (i < nfixed) {
            if (c.kind == JL_FFI_SCALAR)
                decl[nw] = t;
            jl_ffi_push_arg(&c, t, args[i], a, &na, want, &nw, &copies);
            continue;
        }
        size_t size, align;
        jl_ffi_vararg_layout(&c, t, what, &size, &align);
        offset = LLT_ALIGN(offset, align);
        uint64_t one[2];
        char letters[2];
        size_t n1 = 0, nl = 0;
        jl_ffi_push_arg(&c, t, args[i], one, &n1, letters, &nl, &copies);
        char *dst = buf + offset;
        if (c.kind == JL_FFI_POINTER || c.kind == JL_FFI_MEMORY)
            memcpy(dst, &one[0], sizeof(void*));
        else if (c.kind == JL_FFI_WIDE)
            memcpy(dst, one, 16);
        else if (c.kind == JL_FFI_SCALAR && jl_is_primitivetype(t) && jl_datatype_size(t) < 4)
            memcpy(dst, &one[0], 4);
        else if (c.kind == JL_FFI_SCALAR)
            memcpy(dst, &one[0], jl_datatype_size(c.scalar));
        offset += size;
    }
    if (variadic) {
        a[na++] = (uint64_t)(uintptr_t)buf;
        want[nw++] = '.';
    }
    want[nw] = '\0';

    // The call is made with the callee's wasm type: a call of another type
    // traps. A result declared as nothing may be one the callee returns, which
    // is then dropped, as C allows. A result the callee does not produce reads
    // as zero. A C integer declared narrower or wider than the callee's
    // integer is zero-extended (the slots and adapters hold 32-bit values so)
    // or truncated (jl_ffi_compatible).
    int dropped = declared_void && strchr("ijfd", sig[0]) != NULL;
    if (!jl_ffi_compatible(f, sig, want, decl, dropped))
        jl_errorf("ccall: %s has the wasm type %s, the call has %s", what, sig, want);
    // the adapter is that of the callee's type, with the variable-argument
    // buffer as a pointer
    memcpy(key, sig, siglen + 1);
    if (variadic)
        key[siglen - 1] = JL_FFI_PTR;
    jl_ffi_call_adapter_t adapter = jl_ffi_find_adapter(key);
    if (adapter == NULL)
        jl_errorf("ccall in interpreted code: no adapter of wasm type %s is linked into the module, so %s cannot be called", key, what);

    jl_task_t *ct = jl_current_task;
    int8_t gc_state = 0;
    if (gc_safe)
        gc_state = jl_gc_safe_enter(ct->ptls);
    uint64_t r = adapter(f, a);
    // an object result is rooted before the transition back, which is a safepoint
    if (boxed_result)
        result = (jl_value_t*)(uintptr_t)r;
    if (gc_safe)
        jl_gc_safe_leave(ct->ptls, gc_state);

    if (rt == (jl_value_t*)jl_bottom_type)
        jl_errorf("ccall: %s returned, but its result is declared Union{}", what);
    if (declared_void)
        result = jl_nothing;
    else if (boxed_result && result == NULL)
        jl_error("ccall: a result of object type is NULL");
    else if (sret != NULL)
        result = jl_new_bits(rt, sret);
    else if (!boxed_result)
        // little-endian: the low bytes of the result hold the value
        result = jl_new_bits(rt, &r);
    JL_GC_POP();
    return result;
}

// The wasm type of a callback taking `at` and returning `rt`, written to
// `type` (2 * len(at) + 3 bytes); an unsupported type is an error.
static void jl_ffi_callback_type(jl_value_t *rt, jl_svec_t *at, char *type)
{
    size_t n = 0;
    jl_ffi_class_t c;
    if (jl_is_abstract_ref_type(rt)) {
        if (jl_tparam0(rt) == (jl_value_t*)jl_any_type)
            jl_error("@cfunction: return type Ref{Any} is invalid. Use Any or Ptr{Any} instead.");
        type[n++] = JL_FFI_PTR;
    }
    else if (rt == (jl_value_t*)jl_nothing_type || rt == (jl_value_t*)jl_bottom_type) {
        type[n++] = 'v';
    }
    else {
        const char *why = jl_ffi_classify(rt, &c);
        if (why)
            jl_ffi_unsupported("@cfunction", "a result", rt, why, &c);
        if (c.kind == JL_FFI_SCALAR || c.kind == JL_FFI_POINTER) {
            type[n++] = c.letter;
        }
        else {
            type[n++] = 'v';
            if (c.kind != JL_FFI_IGNORED)
                type[n++] = JL_FFI_PTR;
        }
    }
    for (size_t i = 0; i < jl_svec_len(at); i++) {
        jl_value_t *t = jl_svecref(at, i);
        if (jl_is_vararg(t))
            jl_error("@cfunction in interpreted code: variadic callbacks are not supported");
        if (jl_is_abstract_ref_type(t)) {
            jl_value_t *T = jl_tparam0(t);
            if (jl_has_free_typevars(T))
                jl_ffi_unsupported("@cfunction", "an argument", t, "a type whose parameters are not known", NULL);
            type[n++] = JL_FFI_PTR;
            continue;
        }
        const char *why = jl_ffi_classify(t, &c);
        if (why == NULL && jl_has_free_typevars(t))
            why = "a type whose parameters are not known";
        if (why)
            jl_ffi_unsupported("@cfunction", "an argument", t, why, &c);
        if (c.kind == JL_FFI_WIDE) {
            type[n++] = 'j';
            type[n++] = 'j';
        }
        else if (c.kind == JL_FFI_MEMORY) {
            type[n++] = JL_FFI_PTR;
        }
        else if (c.kind != JL_FFI_IGNORED) {
            type[n++] = c.letter;
        }
    }
    type[n] = '\0';
}

static void jl_ffi_release(void *cfunction) JL_NOTSAFEPOINT
{
    size_t slot = (size_t)((void**)cfunction)[2];
    if (slot == 0)
        return;
    uv_mutex_lock(&jl_ffi_lock);
    jl_ffi_slot_t *s = &jl_ffi_slots[slot - 1];
    if (s->owner == (jl_value_t*)cfunction) {
        s->used = 0;
        s->owner = NULL;
        s->f = NULL;
        s->types = NULL;
    }
    uv_mutex_unlock(&jl_ffi_lock);
}

// Managed callbacks can also use slots beyond the linked C pools.
static ssize_t jl_ffi_take_slot(size_t pool, jl_value_t *f, jl_svec_t *types, int permanent, int managed) JL_NOTSAFEPOINT
{
    const jl_ffi_adapters_t *a = jl_ffi_linked_adapters();
    ssize_t free_slot = -1;
    uv_mutex_lock(&jl_ffi_lock);
    size_t linked = jl_ffi_nslots_total();
    size_t count = pool == SIZE_MAX ? 0 : a->nslots;
    size_t limit = count + (managed ? jl_ffi_julia_slots : 0);
    // A permanent handle stays canonical even if a linked slot becomes free.
    for (size_t k = 0; k < limit; k++) {
        size_t slot = k < count ? pool * count + k : linked + (k - count);
        jl_ffi_slot_t *s = &jl_ffi_slots[slot];
        if (!s->used) {
            if (free_slot < 0)
                free_slot = slot;
            if (!permanent)
                break;
        }
        else if (permanent && s->owner == NULL && s->f == f && s->types == types) {
            uv_mutex_unlock(&jl_ffi_lock);
            return slot;
        }
    }
    if (free_slot < 0 && managed) {
        size_t total = linked + jl_ffi_julia_slots;
        if (total >= SIZE_MAX / sizeof(jl_ffi_slot_t)) {
            uv_mutex_unlock(&jl_ffi_lock);
            return -1;
        }
        jl_ffi_slot_t *slots = (jl_ffi_slot_t*)realloc(jl_ffi_slots, (total + 1) * sizeof(*slots));
        if (slots == NULL) {
            uv_mutex_unlock(&jl_ffi_lock);
            return -1;
        }
        jl_ffi_slots = slots;
        jl_ffi_julia_slots++;
        free_slot = total;
    }
    if (free_slot >= 0) {
        jl_ffi_slot_t *s = &jl_ffi_slots[free_slot];
        s->used = 1;
        s->managed = managed;
        s->f = f;
        s->types = types;
        s->owner = NULL;
    }
    uv_mutex_unlock(&jl_ffi_lock);
    return free_slot;
}

// The number of wasm values an argument of a callback takes.
static size_t jl_ffi_callback_words(jl_value_t *t)
{
    if (jl_is_abstract_ref_type(t))
        return 1;
    jl_ffi_class_t c;
    jl_ffi_classify(t, &c);
    return c.kind == JL_FFI_IGNORED ? 0 : c.kind == JL_FFI_WIDE ? 2 : 1;
}

// The callback of a type no C code in the module calls. A call through it as
// that type is impossible and wasm traps a call of another type, except of its
// own type, void(void), which a C caller makes only through a pointer of the
// wrong type: that call stops the process without entering Julia.
static void jl_ffi_uncallable_callback(void) JL_NOTSAFEPOINT
{
    jl_safe_printf("fatal: C code called a @cfunction callback as void(void); "
                   "the callback has a wasm type that no C code in the module calls\n");
    abort();
}

// Expr(:cfunction, type, callable, rt, at, cc) with evaluated operands: a C
// function pointer of the callback type, which calls `fobj` on the task that
// calls it, in the latest world. With type Ptr{Cvoid}, the callback is
// permanent and shared by every request for the same callable and types; with
// type Base.CFunction it belongs to the CFunction returned, unless the
// callable is a singleton or a type, and is released when the CFunction is
// finalized. A signature no C code calls uses jl_ffi_uncallable_callback
// unless it needs a distinct handle for Julia-to-Julia dispatch.
jl_value_t *jl_interpret_cfunction(jl_value_t *type, jl_value_t *fobj, jl_value_t *rt, jl_value_t *at, jl_value_t *cc)
{
    JL_TYPECHK(cfunction, simplevector, at);
    if (cc != (jl_value_t*)jl_symbol("ccall") && cc != (jl_value_t*)jl_symbol("cdecl"))
        jl_errorf("@cfunction: calling convention %s is not supported",
                  jl_is_symbol(cc) ? jl_symbol_name((jl_sym_t*)cc) : "?");
    int as_pointer = type == (jl_value_t*)jl_voidpointer_type;
    if (!as_pointer) {
        jl_value_t *cfunction_type = jl_base_module != NULL ?
            jl_get_global(jl_base_module, jl_symbol("CFunction")) : NULL;
        if (cfunction_type == NULL || type != cfunction_type)
            jl_type_error("cfunction", (jl_value_t*)jl_voidpointer_type, type);
        // (ptr::Ptr{Cvoid}, f::Any, _1::Ptr{Cvoid}, _2::Ptr{Cvoid}), as written below
        jl_datatype_t *dt = (jl_datatype_t*)type;
        if (jl_datatype_nfields(dt) != 4 || jl_field_isptr(dt, 0) || !jl_field_isptr(dt, 1) ||
            jl_field_isptr(dt, 2) || jl_field_isptr(dt, 3) || jl_field_offset(dt, 1) != sizeof(void*) ||
            jl_field_offset(dt, 2) != 2 * sizeof(void*) || jl_field_offset(dt, 3) != 3 * sizeof(void*))
            jl_error("@cfunction: Base.CFunction does not have the fields it is made with");
    }
    if (jl_svec_len(at) > JL_FFI_MAX_CALLBACK_ARGS) {
        // No function type of more parameters than engines accept can exist.
        size_t nparams = 0;
        jl_ffi_class_t rc;
        if (!jl_is_abstract_ref_type(rt) && rt != (jl_value_t*)jl_nothing_type &&
            rt != (jl_value_t*)jl_bottom_type && jl_ffi_classify(rt, &rc) == NULL &&
            (rc.kind == JL_FFI_WIDE || rc.kind == JL_FFI_MEMORY))
            nparams++;
        for (size_t i = 0; i < jl_svec_len(at); i++) {
            jl_value_t *t = jl_svecref(at, i);
            if (jl_is_vararg(t)) {
                nparams++;
                continue;
            }
            if (!jl_is_abstract_ref_type(t)) {
                jl_ffi_class_t c;
                const char *why = jl_ffi_classify(t, &c);
                if (why)
                    jl_ffi_unsupported("@cfunction", "an argument", t, why, &c);
            }
            nparams += jl_ffi_callback_words(t);
        }
        if (nparams > JL_WASM_MAX_FUNCTION_PARAMS)
            jl_errorf("@cfunction: the callback takes %zu WebAssembly parameters, but WebAssembly engines accept at most %d",
                      nparams, JL_WASM_MAX_FUNCTION_PARAMS);
        jl_errorf("@cfunction: a callback takes at most %d arguments", JL_FFI_MAX_CALLBACK_ARGS);
    }
    char wtype[2 * JL_FFI_MAX_CALLBACK_ARGS + 3];
    int managed = jl_wasm_julia_signature(rt, (jl_svec_t*)at);
    jl_ffi_callback_type(rt, (jl_svec_t*)at, wtype);
    ssize_t pool = jl_ffi_find_pool(wtype);
    if (!managed && pool < 0) {
        void *fptr = (void*)&jl_ffi_uncallable_callback;
        if (as_pointer)
            return jl_box_voidpointer(fptr);
        jl_value_t *result = jl_new_struct_uninit((jl_datatype_t*)type);
        JL_GC_PUSH1(&result);
        ((void**)result)[0] = fptr;
        ((jl_value_t**)result)[1] = fobj;
        jl_gc_wb(result, &((jl_value_t**)result)[1], fobj);
        ((void**)result)[2] = NULL;
        ((void**)result)[3] = NULL;
        JL_GC_POP();
        return result;
    }
    const jl_ffi_adapters_t *a = jl_ffi_linked_adapters();
    uv_mutex_lock(&jl_ffi_lock);
    if (jl_ffi_slots == NULL)
        jl_ffi_slots = (jl_ffi_slot_t*)calloc(jl_ffi_nslots_total(), sizeof(jl_ffi_slot_t));
    uv_mutex_unlock(&jl_ffi_lock);
    if (jl_ffi_slots == NULL)
        jl_throw(jl_memory_exception);

    int permanent = as_pointer || jl_is_type(fobj) ||
                    ((jl_datatype_t*)jl_typeof(fobj))->instance == fobj;
    jl_svec_t *types = NULL;
    jl_value_t *result = NULL;
    JL_GC_PUSH3(&types, &result, &fobj);
    types = jl_alloc_svec(jl_svec_len(at) + 1);
    jl_svecset(types, 0, rt);
    for (size_t i = 0; i < jl_svec_len(at); i++)
        jl_svecset(types, i + 1, jl_svecref(at, i));
    types = (jl_svec_t*)jl_as_global_root((jl_value_t*)types, 1);
    if (permanent)
        fobj = jl_as_global_root(fobj, 1);
    ssize_t slot = jl_ffi_take_slot(pool, fobj, types, permanent, managed);
    if (managed && slot < 0)
        jl_throw(jl_memory_exception);
    if (slot < 0) {
        // the CFunctions that own callbacks of this type may be garbage
        jl_task_t *ct = jl_current_task;
        jl_gc_collect(JL_GC_FULL);
        jl_gc_run_pending_finalizers(ct);
        slot = jl_ffi_take_slot(pool, fobj, types, permanent, managed);
    }
    if (slot < 0)
        jl_errorf("@cfunction: all %d callbacks of wasm type %s are in use",
                  (int)a->nslots, wtype);
    size_t linked = jl_ffi_nslots_total();
    void *fptr = (size_t)slot < linked ? a->pools[pool].functions[slot % a->nslots] :
                 (void*)(uintptr_t)(JL_WASM_MAX_TABLE_SIZE + ((size_t)slot - linked));
    if (as_pointer) {
        JL_GC_POP();
        return jl_box_voidpointer(fptr);
    }
    result = jl_new_struct_uninit((jl_datatype_t*)type);
    ((void**)result)[0] = fptr;
    ((jl_value_t**)result)[1] = fobj;
    jl_gc_wb(result, &((jl_value_t**)result)[1], fobj);
    ((void**)result)[2] = permanent ? NULL : (void*)(uintptr_t)(slot + 1);
    ((void**)result)[3] = NULL;
    if (!permanent) {
        uv_mutex_lock(&jl_ffi_lock);
        jl_ffi_slots[slot].owner = result;
        uv_mutex_unlock(&jl_ffi_lock);
        jl_gc_add_ptr_finalizer(jl_current_task->ptls, result, (void*)&jl_ffi_release);
    }
    JL_GC_POP();
    return result;
}

static jl_value_t *jl_resolve_callback_type(jl_value_t *t, jl_value_t **bindings, size_t nbindings)
{
    if (!jl_has_free_typevars(t))
        return t;
    int dependent = 0;
    for (size_t i = 0; i < nbindings; i++) {
        jl_tvar_t *var = (jl_tvar_t*)bindings[2 * i];
        if (jl_has_typevar(t, var)) {
            if (bindings[2 * i + 1] == (jl_value_t*)var)
                jl_undefined_var_error(var->name, (jl_value_t*)jl_static_parameter_sym);
            dependent = 1;
        }
    }
    if (!dependent)
        return t;
    jl_value_t *resolved = jl_instantiate_type_with(t, bindings, nbindings);
    if (!jl_is_type(resolved) || jl_has_free_typevars(resolved))
        jl_error("@cfunction: could not resolve the static parameters of the callback signature");
    return resolved;
}

static void jl_ffi_resolve_types(jl_value_t **rt, jl_svec_t **args, jl_unionall_t *env, jl_svec_t *sparams)
{
    size_t nbindings = jl_subtype_env_size((jl_value_t*)env);
    jl_value_t **bindings;
    JL_GC_PUSHARGS(bindings, 2 * nbindings);
    for (size_t i = 0; i < nbindings; i++, env = (jl_unionall_t*)env->body) {
        jl_value_t *var = (jl_value_t*)env->var;
        jl_value_t *value = jl_sparam_defined_value(jl_svecref(sparams, i));
        bindings[2 * i] = var;
        // An unbound parameter maps to itself until a signature references it.
        bindings[2 * i + 1] = value ? value : var;
    }
    *rt = jl_resolve_callback_type(*rt, bindings, nbindings);
    *args = jl_svec_copy(*args);
    for (size_t i = 0; i < jl_svec_len(*args); i++) {
        jl_value_t *t = jl_svecref(*args, i);
        jl_svecset(*args, i, jl_resolve_callback_type(t, bindings, nbindings));
    }
    JL_GC_POP();
}

jl_value_t *jl_wasm_call_julia(void *ptr, jl_value_t *rt, jl_svec_t *at, jl_value_t **args,
                               jl_unionall_t *env, jl_svec_t *sparams)
{
    JL_GC_PUSH3(&rt, &at, &sparams);
    if (env)
        jl_ffi_resolve_types(&rt, &at, env, sparams);
    jl_value_t *result = jl_ffi_invoke_julia(ptr, rt, at, args);
    JL_GC_POP();
    return result;
}

jl_value_t *jl_cfunction_with_sparams(jl_value_t *type, jl_value_t *fobj, jl_value_t *rt, jl_svec_t *at,
                                     jl_unionall_t *env, jl_svec_t *sparams)
{
    jl_svec_t *args = at;
    JL_GC_PUSH4(&fobj, &sparams, &rt, &args);
    jl_ffi_resolve_types(&rt, &args, env, sparams);
    if (!jl_wasm_julia_signature(rt, args)) {
        for (size_t i = 0; i < jl_svec_len(at); i++) {
            jl_value_t *resolved = jl_svecref(args, i);
            if (resolved != jl_svecref(at, i) && jl_is_abstract_ref_type(resolved)) {
                jl_value_t *element = jl_tparam0(resolved);
                // Only C trampolines can erase the type of a direct object reference.
                if (element != (jl_value_t*)jl_any_type && !jl_ffi_is_concrete_immutable(element))
                    jl_svecset(args, i, (jl_value_t*)jl_any_type);
            }
        }
    }
    jl_value_t *result = jl_interpret_cfunction(type, fobj, rt, (jl_value_t*)args, (jl_value_t*)jl_symbol("ccall"));
    JL_GC_POP();
    return result;
}

// Called by the callback function of `slot` with its wasm arguments (each in
// a 64-bit slot, a 32-bit value in the low half); returns its wasm result.
uint64_t jl_ffi_callback(size_t slot, const uint64_t *args) JL_CANSAFEPOINT;
uint64_t jl_ffi_callback(size_t slot, const uint64_t *args)
{
    jl_task_t *ct = jl_get_current_task();
    if (ct == NULL) {
        jl_safe_printf("fatal: a callback of interpreted code was called on a thread Julia does not know\n");
        abort();
    }
    int8_t gc_state = jl_gc_unsafe_enter(ct->ptls);
    size_t last_age = ct->world_age;
    ct->world_age = jl_atomic_load_acquire(&jl_world_counter);
    jl_check_stack_limit(ct->ptls);
    if (jl_ffi_slots == NULL || slot >= jl_ffi_nslots_total() || !jl_ffi_slots[slot].used)
        jl_errorf("cfunction: callback %d was called after it was released", (int)slot);
    jl_ffi_slot_t *s = &jl_ffi_slots[slot];
    if (s->managed)
        jl_error("cfunction: C cannot call a Julia callback with a reference-containing signature");
    jl_svec_t *types = s->types;
    jl_value_t *rt = jl_svecref(types, 0);
    // at most JL_FFI_MAX_CALLBACK_ARGS, checked when the callback was made
    size_t n = jl_svec_len(types) - 1;
    size_t nroots = n + 1;
    for (size_t i = 0; i < n; i++) {
        jl_value_t *t = jl_svecref(types, i + 1);
        if (jl_is_abstract_ref_type(t) && jl_ffi_is_concrete_immutable(jl_tparam0(t))) {
            size_t count = ((jl_datatype_t*)jl_tparam0(t))->layout->npointers;
            if (count > (SIZE_MAX - 16) / sizeof(void*) - 2 - nroots)
                jl_wasm_throw_stack_overflow();
            nroots += count;
        }
    }
    jl_check_stack_limit_for(ct->ptls, (nroots + 2) * sizeof(void*) + 16);
    jl_value_t **jargs;
    JL_GC_PUSHARGS(jargs, nroots);
    jargs[0] = s->f;
    jl_ffi_class_t rc;
    rc.kind = JL_FFI_IGNORED;
    int boxed_result = jl_is_abstract_ref_type(rt);
    if (!boxed_result && rt != (jl_value_t*)jl_nothing_type && rt != (jl_value_t*)jl_bottom_type) {
        jl_ffi_classify(rt, &rc);
        boxed_result = rc.kind == JL_FFI_POINTER;
    }
    int has_sret = rc.kind == JL_FFI_WIDE || rc.kind == JL_FFI_MEMORY;
    void *sret = has_sret ? (void*)(uintptr_t)args[0] : NULL;
    if (has_sret && sret == NULL)
        jl_error("cfunction: the result pointer is NULL");
    // Root direct and embedded Julia references before allocating any boxes.
    size_t root = n + 1;
    for (int pass = 0; pass < 2; pass++) {
        size_t k = has_sret;
        for (size_t i = 0; i < n; i++) {
            jl_value_t *t = jl_svecref(types, i + 1);
            size_t words = jl_ffi_callback_words(t);
            const uint64_t *w = &args[k];
            k += words;
            if (jl_is_abstract_ref_type(t)) {
                // as gen_cfun_wrapper: Ref{Any} points to an object reference, a
                // concrete immutable T to a value, anything else to an object
                jl_value_t *T = jl_tparam0(t);
                void *p = (void*)(uintptr_t)w[0];
                int is_value = T != (jl_value_t*)jl_any_type && jl_ffi_is_concrete_immutable(T);
                if (pass == 1 && !is_value)
                    continue;
                if (p == NULL)
                    jl_errorf("cfunction: argument %d, of type Ref, is NULL", (int)i + 1);
                if (pass == 0 && is_value) {
                    jl_datatype_t *dt = (jl_datatype_t*)T;
                    for (size_t j = 0; j < dt->layout->npointers; j++) {
                        size_t offset = (size_t)jl_ptr_offset(dt, j) * sizeof(void*);
                        memcpy(&jargs[root++], (const char*)p + offset, sizeof(void*));
                    }
                    continue;
                }
                if (T == (jl_value_t*)jl_any_type) {
                    jargs[i + 1] = *(jl_value_t**)p;
                    if (jargs[i + 1] == NULL)
                        jl_throw(jl_undefref_exception);
                }
                else {
                    jargs[i + 1] = is_value ? jl_new_bits(T, p) : (jl_value_t*)p;
                }
                continue;
            }
            jl_ffi_class_t c;
            jl_ffi_classify(t, &c);
            if ((c.kind == JL_FFI_POINTER) != (pass == 0))
                continue;
            if (c.kind == JL_FFI_POINTER) {
                jargs[i + 1] = (jl_value_t*)(uintptr_t)w[0];
                if (jargs[i + 1] == NULL)
                    jl_errorf("cfunction: argument %d, an object, is NULL", (int)i + 1);
            }
            else if (c.kind == JL_FFI_SCALAR) {
                uint64_t bits = w[0];
                jargs[i + 1] = jl_new_bits(t, &bits);
            }
            else if (c.kind == JL_FFI_WIDE) {
                uint64_t bits[2] = {w[0], w[1]};
                jargs[i + 1] = jl_new_bits(t, bits);
            }
            else if (c.kind == JL_FFI_MEMORY) {
                if (w[0] == 0)
                    jl_errorf("cfunction: argument %d, a struct passed in memory, is NULL", (int)i + 1);
                jargs[i + 1] = jl_new_bits(t, (void*)(uintptr_t)w[0]);
            }
            else {
                jargs[i + 1] = jl_new_bits(t, NULL);
            }
        }
    }
    jl_value_t *r = jl_apply(jargs, n + 1);
    jargs[0] = r;
    jl_value_t *declared = jl_is_abstract_ref_type(rt) ? jl_tparam0(rt) : rt;
    if (!jl_has_free_typevars(declared) && !jl_isa(r, declared))
        jl_type_error("cfunction", declared, r);
    uint64_t ret = 0;
    if (boxed_result)
        ret = (uint64_t)(uintptr_t)r;
    else if (sret != NULL)
        memcpy(sret, jl_data_ptr(r), jl_datatype_size(rt));
    else if (rc.kind == JL_FFI_SCALAR && jl_is_primitivetype(rt))
        // the caller reads an integer narrower than 32 bits as extended by its
        // signedness (signext and zeroext results)
        ret = jl_ffi_load_scalar(rc.scalar, jl_data_ptr(r));
    else if (rc.kind == JL_FFI_SCALAR)
        memcpy(&ret, jl_data_ptr(r), jl_datatype_size(rt));
    ct->world_age = last_age;
    // the result stays rooted through the transition, which is a safepoint
    jl_gc_unsafe_leave(ct->ptls, gc_state);
    JL_GC_POP();
    return ret;
}
#endif

void jl_init_runtime_ccall(void)
{
    JL_MUTEX_INIT(&libmap_lock, "libmap_lock");
    strhash_new(&libMap, 16);
    uv_mutex_init(&trampoline_lock);
#if defined(_CPU_WASM_)
    uv_mutex_init(&jl_ffi_lock);
#endif
}
