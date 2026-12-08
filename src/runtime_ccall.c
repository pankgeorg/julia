// This file is a part of Julia. License is MIT: https://julialang.org/license

#include <string.h>
#include <stdio.h>

#include "julia.h"
#include "julia_internal.h"
#include "processor.h"
#include "julia_assert.h"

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
    return NULL;
}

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
} jl_ffi_class_t;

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

// Classify `t`; on failure, return what makes it impossible.
static const char *jl_ffi_classify(jl_value_t *t, jl_ffi_class_t *c) JL_NOTSAFEPOINT
{
    c->scalar = NULL;
    c->letter = JL_FFI_PTR;
    if (jl_is_cpointer_type(t)) {
        // a pointer type, possibly with a free parameter
        c->kind = JL_FFI_SCALAR;
        c->scalar = jl_voidpointer_type;
        return NULL;
    }
    if (jl_is_abstract_ref_type(t) || jl_interp_ccall_isboxed(t)) {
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

static void JL_NORETURN jl_ffi_unsupported(const char *api, const char *what, jl_value_t *t, const char *why)
{
    jl_value_t *u = jl_unwrap_unionall(t);
    const char *name = jl_is_datatype(u) ? jl_symbol_name(((jl_datatype_t*)u)->name->name) : "?";
    jl_errorf("%s in interpreted code: %s of type %s is not supported: %s", api, what, name, why);
}

// The wasm value of a scalar stored at `p`, extended as the C ABI extends it.
static uint64_t jl_ffi_load_scalar(jl_datatype_t *s, const void *p) JL_NOTSAFEPOINT
{
    int sgn = jl_subtype((jl_value_t*)s, (jl_value_t*)jl_signed_type);
    switch (jl_datatype_size(s)) {
    case 1: return sgn ? (uint64_t)(int64_t)*(const int8_t*)p : *(const uint8_t*)p;
    case 2: return sgn ? (uint64_t)(int64_t)*(const int16_t*)p : *(const uint16_t*)p;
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
} jl_ffi_slot_t;
static jl_ffi_slot_t *jl_ffi_slots;
static uv_mutex_t jl_ffi_lock;

static size_t jl_ffi_nslots_total(void) JL_NOTSAFEPOINT
{
    const jl_ffi_adapters_t *a = jl_ffi_linked_adapters();
    return a ? a->npools * a->nslots : 0;
}

// The wasm type of the callback function at `f`, or NULL if `f` is none.
static const char *jl_ffi_callback_signature(void *f) JL_NOTSAFEPOINT
{
    const jl_ffi_adapters_t *a = jl_ffi_linked_adapters();
    for (size_t p = 0; a && p < a->npools; p++) {
        for (size_t k = 0; k < a->nslots; k++) {
            if (a->pools[p].functions[k] == f)
                return a->pools[p].type;
        }
    }
    return NULL;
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
            jl_error("ccall: null function pointer");
        *sig = jl_linked_function_signature(f);
        if (*sig == NULL)
            *sig = jl_ffi_callback_signature(f);
        if (*sig == NULL)
            jl_errorf("ccall in interpreted code: the function pointer %p is not a function of a linked library, so the call cannot be checked", f);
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
        jl_error("ccall: null function pointer");
    *sig = info.signature;
    return info.address;
#else
    (void)target; (void)sig;
    jl_errorf("ccall in interpreted code: the wasm type of %s is not known, so the call cannot be checked",
              name ? name : "a function pointer");
#endif
}

// Append the wasm value(s) of argument `v` of declared type `t` (classified as
// `c`) to `a` and their letters to `want`. A struct passed in memory is
// copied to a buffer of the caller's frame first.
#define jl_ffi_push_arg(c, t, v, a, na, want, nw, what) do { \
    if ((c).kind == JL_FFI_POINTER) { \
        if (jl_is_abstract_ref_type(t)) { \
            /* the lowered argument of a Ref{T} parameter is the Ptr unsafe_convert made */ \
            if (!jl_is_cpointer(v)) \
                jl_type_error("ccall argument", (jl_value_t*)jl_voidpointer_type, (v)); \
            (a)[(na)++] = (uint64_t)(uintptr_t)jl_unbox_voidpointer(v); \
        } \
        else { \
            if (!jl_has_free_typevars(t) && !jl_isa((v), (t))) \
                jl_type_error("ccall argument", (t), (v)); \
            (a)[(na)++] = (uint64_t)(uintptr_t)(v); \
        } \
        (want)[(nw)++] = JL_FFI_PTR; \
        break; \
    } \
    if (jl_is_cpointer_type(t) && jl_has_free_typevars(t) ? !jl_is_cpointer(v) : !jl_isa((v), (t))) \
        jl_type_error("ccall argument", (t), (v)); \
    if ((c).kind == JL_FFI_SCALAR) { \
        (a)[(na)++] = jl_ffi_load_scalar((c).scalar, jl_data_ptr(v)); \
        (want)[(nw)++] = (c).letter; \
    } \
    else if ((c).kind == JL_FFI_WIDE) { \
        memcpy(&(a)[(na)], jl_data_ptr(v), 16); \
        (na) += 2; \
        (want)[(nw)++] = 'j'; \
        (want)[(nw)++] = 'j'; \
    } \
    else if ((c).kind == JL_FFI_MEMORY) { \
        size_t sz_ = jl_datatype_size(t); \
        void *copy_ = alloca(sz_); \
        memcpy(copy_, jl_data_ptr(v), sz_); \
        (a)[(na)++] = (uint64_t)(uintptr_t)copy_; \
        (want)[(nw)++] = JL_FFI_PTR; \
    } \
} while (0)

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

jl_value_t *jl_interpret_foreigncall(jl_value_t *target, jl_value_t *rt, jl_value_t *at, size_t nreq,
                                     jl_value_t *cc, jl_value_t **args, size_t nargs)
{
    JL_TYPECHK(ccall, simplevector, at);
    size_t ncargs = jl_svec_len((jl_svec_t*)at);
    if (nargs < ncargs)
        jl_error("ccall: too few arguments");
    jl_sym_t *cc_sym = jl_is_tuple(cc) ? (jl_sym_t*)jl_get_nth_field_noalloc(cc, 0) : (jl_sym_t*)cc;
    // cc is a symbol or (cc, effects, gc_safe), whose last two fields are
    // stored inline
    int gc_safe = jl_is_tuple(cc) && jl_unbox_bool(jl_get_nth_field_checked(cc, 2));
    if (cc_sym == jl_symbol("llvmcall"))
        jl_error("`llvmcall` requires the compiler");
    if (cc_sym != jl_symbol("ccall") && cc_sym != jl_symbol("cdecl"))
        jl_errorf("ccall in interpreted code: calling convention %s is not supported",
                  jl_is_symbol(cc_sym) ? jl_symbol_name(cc_sym) : "?");
    const char *name = jl_interp_ccall_name(target);
    const char *what = name ? name : "a function pointer";
    const char *sig;
    void *f = jl_interp_ccall_resolve(target, name, &sig);
    // nreq is 0 for a fixed-arity call, else the number of fixed arguments.
    // Base declares some fixed-arity callees with nreq == ncargs; such a call
    // is variadic only if the callee is.
    int variadic = nreq != 0 && (nreq < ncargs || jl_ffi_has_variadic_marker(sig));
    size_t nfixed = variadic ? nreq : ncargs;
    if (nfixed > ncargs)
        jl_error("ccall: too few arguments");

    // the wasm values of the call: an optional result pointer, the fixed
    // arguments (a 128-bit one takes two), the optional variable-argument buffer
    uint64_t *a = (uint64_t*)alloca(sizeof(uint64_t) * (2 * ncargs + 2));
    char *want = (char*)alloca(2 * ncargs + 4);
    size_t na = 0, nw = 0;
    jl_ffi_class_t rc;
    rc.kind = JL_FFI_IGNORED;
    void *sret = NULL;
    int boxed_result = 0;
    int declared_void = rt == (jl_value_t*)jl_nothing_type || rt == (jl_value_t*)jl_bottom_type;
    if (declared_void) {
        want[nw++] = 'v';
    }
    else {
        const char *why = jl_ffi_classify(rt, &rc);
        if (why)
            jl_ffi_unsupported("ccall", "a result", rt, why);
        if (rc.kind == JL_FFI_POINTER) {
            boxed_result = 1;
            want[nw++] = JL_FFI_PTR;
        }
        else if (rc.kind == JL_FFI_SCALAR) {
            want[nw++] = rc.letter;
        }
        else {
            want[nw++] = 'v';
            if (rc.kind != JL_FFI_IGNORED) {
                sret = alloca(jl_datatype_size(rt));
                a[na++] = (uint64_t)(uintptr_t)sret;
                want[nw++] = JL_FFI_PTR;
            }
        }
    }
    for (size_t i = 0; i < nfixed; i++) {
        jl_value_t *t = jl_svecref(at, i);
        jl_ffi_class_t c;
        const char *why = jl_ffi_classify(t, &c);
        if (why)
            jl_ffi_unsupported("ccall", "an argument", t, why);
        jl_ffi_push_arg(c, t, args[i], a, na, want, nw, what);
    }
    if (variadic) {
        size_t total = 0;
        jl_ffi_class_t *cs = (jl_ffi_class_t*)alloca(sizeof(jl_ffi_class_t) * (ncargs - nfixed + 1));
        size_t *offsets = (size_t*)alloca(sizeof(size_t) * (ncargs - nfixed + 1));
        for (size_t i = nfixed; i < ncargs; i++) {
            jl_value_t *t = jl_svecref(at, i);
            jl_ffi_class_t *c = &cs[i - nfixed];
            const char *why = jl_ffi_classify(t, c);
            if (why)
                jl_ffi_unsupported("ccall", "a variable argument", t, why);
            size_t size, align;
            jl_ffi_vararg_layout(c, t, what, &size, &align);
            total = LLT_ALIGN(total, align);
            offsets[i - nfixed] = total;
            total += size;
        }
        char *buf = (char*)alloca(total + 16);
        buf = (char*)LLT_ALIGN((uintptr_t)buf, 16);
        memset(buf, 0, total);
        for (size_t i = nfixed; i < ncargs; i++) {
            jl_value_t *t = jl_svecref(at, i);
            jl_ffi_class_t *c = &cs[i - nfixed];
            uint64_t one[2];
            char letters[2];
            size_t n1 = 0, nl = 0;
            jl_ffi_push_arg(*c, t, args[i], one, n1, letters, nl, what);
            char *dst = buf + offsets[i - nfixed];
            if (c->kind == JL_FFI_POINTER || c->kind == JL_FFI_MEMORY)
                memcpy(dst, &one[0], sizeof(void*));
            else if (c->kind == JL_FFI_WIDE)
                memcpy(dst, one, 16);
            else if (c->kind == JL_FFI_SCALAR && jl_is_primitivetype(t) && jl_datatype_size(t) < 4)
                memcpy(dst, &one[0], 4);
            else if (c->kind == JL_FFI_SCALAR)
                memcpy(dst, &one[0], jl_datatype_size(c->scalar));
        }
        a[na++] = (uint64_t)(uintptr_t)buf;
        want[nw++] = '.';
    }
    want[nw] = '\0';

    // The declared wasm type must be the callee's: a call of another type
    // traps. A result declared as nothing may be one the callee returns, which
    // is then dropped, as C allows.
    if (strlen(sig) == 0)
        jl_errorf("ccall in interpreted code: the wasm type of %s is not known, so the call cannot be checked", what);
    int dropped = declared_void && strchr("ijfd", sig[0]) != NULL;
    if (strcmp(sig + 1, want + 1) != 0 || (sig[0] != want[0] && !dropped))
        jl_errorf("ccall: %s has the wasm type %s, the call has %s", what, sig, want);
    // the adapter is that of the callee's type, with the variable-argument
    // buffer as a pointer
    char *key = (char*)alloca(strlen(sig) + 1);
    strcpy(key, sig);
    if (variadic)
        key[strlen(key) - 1] = JL_FFI_PTR;
    jl_ffi_call_adapter_t adapter = jl_ffi_find_adapter(key);
    if (adapter == NULL)
        jl_errorf("ccall in interpreted code: no adapter of wasm type %s is linked into the module, so %s cannot be called", key, what);

    jl_task_t *ct = jl_current_task;
    int8_t gc_state = 0;
    if (gc_safe)
        gc_state = jl_gc_safe_enter(ct->ptls);
    uint64_t r = adapter(f, a);
    if (gc_safe)
        jl_gc_safe_leave(ct->ptls, gc_state);

    if (rt == (jl_value_t*)jl_bottom_type)
        jl_errorf("ccall: %s returned, but its result is declared Union{}", what);
    if (declared_void)
        return jl_nothing;
    if (boxed_result) {
        jl_value_t *v = (jl_value_t*)(uintptr_t)r;
        if (v == NULL)
            jl_error("ccall: a result of object type is NULL");
        return v;
    }
    if (sret != NULL)
        return jl_new_bits(rt, sret);
    // little-endian: the low bytes of the result hold the value
    return jl_new_bits(rt, &r);
}

// The wasm type of a callback taking `at` and returning `rt`, written to
// `type` (2 * len(at) + 3 bytes); an unsupported type is an error.
static void jl_ffi_callback_type(jl_value_t *rt, jl_svec_t *at, char *type)
{
    size_t n = 0;
    jl_ffi_class_t c;
    if (jl_is_abstract_ref_type(rt)) {
        type[n++] = JL_FFI_PTR;
    }
    else if (rt == (jl_value_t*)jl_nothing_type || rt == (jl_value_t*)jl_bottom_type) {
        type[n++] = 'v';
    }
    else {
        const char *why = jl_ffi_classify(rt, &c);
        if (why)
            jl_ffi_unsupported("@cfunction", "a result", rt, why);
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
                jl_ffi_unsupported("@cfunction", "an argument", t, "a type whose parameters are not known");
            if (T != (jl_value_t*)jl_any_type && jl_ffi_is_concrete_immutable(T) &&
                ((jl_datatype_t*)T)->layout->npointers != 0)
                jl_ffi_unsupported("@cfunction", "an argument", t, "a struct that holds references to Julia objects");
            type[n++] = JL_FFI_PTR;
            continue;
        }
        const char *why = jl_ffi_classify(t, &c);
        if (why == NULL && jl_has_free_typevars(t))
            why = "a type whose parameters are not known";
        if (why)
            jl_ffi_unsupported("@cfunction", "an argument", t, why);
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

// A free slot of `pool`, or the permanent one that has `f` and `types`, or -1.
static ssize_t jl_ffi_take_slot(size_t pool, jl_value_t *f, jl_svec_t *types, int permanent) JL_NOTSAFEPOINT
{
    const jl_ffi_adapters_t *a = jl_ffi_linked_adapters();
    ssize_t free_slot = -1;
    uv_mutex_lock(&jl_ffi_lock);
    for (size_t k = 0; k < a->nslots; k++) {
        size_t slot = pool * a->nslots + k;
        jl_ffi_slot_t *s = &jl_ffi_slots[slot];
        if (!s->used) {
            if (free_slot < 0)
                free_slot = slot;
        }
        else if (permanent && s->owner == NULL && s->f == f && s->types == types) {
            uv_mutex_unlock(&jl_ffi_lock);
            return slot;
        }
    }
    if (free_slot >= 0) {
        jl_ffi_slot_t *s = &jl_ffi_slots[free_slot];
        s->used = 1;
        s->f = f;
        s->types = types;
        s->owner = NULL;
    }
    uv_mutex_unlock(&jl_ffi_lock);
    return free_slot;
}

// Expr(:cfunction, type, callable, rt, at, cc) with evaluated operands: a C
// function pointer of the callback type, which calls `fobj` on the task that
// calls it, in the latest world. With type Ptr{Cvoid}, the callback is
// permanent and shared by every request for the same callable and types; with
// type CFunction it belongs to the CFunction returned, unless the callable is
// a singleton or a type, and is released when the CFunction is finalized.
jl_value_t *jl_interpret_cfunction(jl_value_t *type, jl_value_t *fobj, jl_value_t *rt, jl_value_t *at, jl_value_t *cc)
{
    JL_TYPECHK(cfunction, simplevector, at);
    if (cc != (jl_value_t*)jl_symbol("ccall") && cc != (jl_value_t*)jl_symbol("cdecl"))
        jl_errorf("@cfunction in interpreted code: calling convention %s is not supported",
                  jl_is_symbol(cc) ? jl_symbol_name((jl_sym_t*)cc) : "?");
    int as_pointer = type == (jl_value_t*)jl_voidpointer_type;
    if (!as_pointer && (!jl_is_datatype(type) || jl_datatype_size(type) != 4 * sizeof(void*) ||
                        jl_datatype_nfields(type) != 4))
        jl_type_error("cfunction", (jl_value_t*)jl_voidpointer_type, type);
    char *wtype = (char*)alloca(2 * jl_svec_len(at) + 3);
    jl_ffi_callback_type(rt, (jl_svec_t*)at, wtype);
    ssize_t pool = jl_ffi_find_pool(wtype);
    if (pool < 0)
        jl_errorf("@cfunction in interpreted code: no C code in the module calls a function pointer of wasm type %s, so the module has no callback of that type", wtype);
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
    ssize_t slot = jl_ffi_take_slot(pool, fobj, types, permanent);
    if (slot < 0) {
        // the CFunctions that own callbacks of this type may be garbage
        jl_task_t *ct = jl_current_task;
        jl_gc_collect(JL_GC_FULL);
        jl_gc_run_pending_finalizers(ct);
        slot = jl_ffi_take_slot(pool, fobj, types, permanent);
    }
    if (slot < 0)
        jl_errorf("@cfunction in interpreted code: all %d callbacks of wasm type %s are in use",
                  (int)a->nslots, wtype);
    void *fptr = a->pools[pool].functions[slot % a->nslots];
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
    if (jl_ffi_slots == NULL || slot >= jl_ffi_nslots_total() || !jl_ffi_slots[slot].used)
        jl_errorf("cfunction: callback %d was called after it was released", (int)slot);
    jl_ffi_slot_t *s = &jl_ffi_slots[slot];
    jl_svec_t *types = s->types;
    jl_value_t *rt = jl_svecref(types, 0);
    size_t n = jl_svec_len(types) - 1;
    jl_value_t **jargs;
    JL_GC_PUSHARGS(jargs, n + 1);
    jargs[0] = s->f;
    size_t k = 0;
    void *sret = NULL;
    jl_ffi_class_t rc;
    rc.kind = JL_FFI_IGNORED;
    int boxed_result = jl_is_abstract_ref_type(rt);
    if (!boxed_result && rt != (jl_value_t*)jl_nothing_type && rt != (jl_value_t*)jl_bottom_type) {
        jl_ffi_classify(rt, &rc);
        boxed_result = rc.kind == JL_FFI_POINTER;
        if (rc.kind == JL_FFI_WIDE || rc.kind == JL_FFI_MEMORY)
            sret = (void*)(uintptr_t)args[k++];
    }
    for (size_t i = 0; i < n; i++) {
        jl_value_t *t = jl_svecref(types, i + 1);
        if (jl_is_abstract_ref_type(t)) {
            // as gen_cfun_wrapper: Ref{Any} points to an object reference, a
            // concrete immutable T to a value, anything else to an object
            jl_value_t *T = jl_tparam0(t);
            void *p = (void*)(uintptr_t)args[k++];
            if (T == (jl_value_t*)jl_any_type)
                jargs[i + 1] = *(jl_value_t**)p;
            else if (jl_ffi_is_concrete_immutable(T))
                jargs[i + 1] = jl_new_bits(T, p);
            else
                jargs[i + 1] = (jl_value_t*)p;
            continue;
        }
        jl_ffi_class_t c;
        jl_ffi_classify(t, &c);
        if (c.kind == JL_FFI_POINTER) {
            jargs[i + 1] = (jl_value_t*)(uintptr_t)args[k++];
        }
        else if (c.kind == JL_FFI_SCALAR) {
            uint64_t bits = args[k++];
            jargs[i + 1] = jl_new_bits(t, &bits);
        }
        else if (c.kind == JL_FFI_WIDE) {
            uint64_t bits[2] = {args[k], args[k + 1]};
            k += 2;
            jargs[i + 1] = jl_new_bits(t, bits);
        }
        else if (c.kind == JL_FFI_MEMORY) {
            jargs[i + 1] = jl_new_bits(t, (void*)(uintptr_t)args[k++]);
        }
        else {
            jargs[i + 1] = jl_new_bits(t, NULL);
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
    else if (rc.kind == JL_FFI_SCALAR)
        memcpy(&ret, jl_data_ptr(r), jl_datatype_size(rt));
    JL_GC_POP();
    ct->world_age = last_age;
    jl_gc_unsafe_leave(ct->ptls, gc_state);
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
