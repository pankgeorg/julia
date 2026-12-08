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
// `ccall` from interpreted code. wasm checks the exact type of every indirect
// call, so the callee is called through an adapter of its own type: one per
// signature over the argument classes i32 (0) and i64 (1), with up to
// JL_INTERP_CCALL_MAXARGS arguments, returning nothing (V), i32 (I) or i64 (L).
// Floating-point and aggregate arguments and results, and variadic callees,
// need classes this table does not have.

typedef uint64_t (*jl_ccall_adapter_t)(void *f, const uint64_t *a) JL_CANSAFEPOINT;

#define JL_CCA_T0 uint32_t
#define JL_CCA_T1 uint64_t
#define JL_CCA_RT_V void
#define JL_CCA_RT_I uint32_t
#define JL_CCA_RT_L uint64_t
#define JL_CCA_RET_V(call) call; return 0;
#define JL_CCA_RET_I(call) return call;
#define JL_CCA_RET_L(call) return call;
#define JL_CCA_A(x, i) (JL_CCA_T##x)a[i]

#define JL_CCA_DEFINE(R, name, params, args, idx) \
    static uint64_t jl_cca_##R##_##name(void *f, const uint64_t *a) JL_CANSAFEPOINT \
    { (void)a; JL_CCA_RET_##R(((JL_CCA_RT_##R (*)params)f)args) }
#define JL_CCA_ENTRY(R, name, params, args, idx) [idx] = &jl_cca_##R##_##name,

// idx: the signatures of fewer arguments come first, then the classes as bits
#define JL_CCA_0(M, R) M(R, , (void), (), 0)
#define JL_CCA_1(M, R, x) M(R, x, (JL_CCA_T##x), (JL_CCA_A(x, 0)), 1 + (x))
#define JL_CCA_2(M, R, x, y) M(R, x##y, (JL_CCA_T##x, JL_CCA_T##y), \
    (JL_CCA_A(x, 0), JL_CCA_A(y, 1)), 3 + (x | y << 1))
#define JL_CCA_3(M, R, x, y, z) M(R, x##y##z, (JL_CCA_T##x, JL_CCA_T##y, JL_CCA_T##z), \
    (JL_CCA_A(x, 0), JL_CCA_A(y, 1), JL_CCA_A(z, 2)), 7 + (x | y << 1 | z << 2))
#define JL_CCA_4(M, R, x, y, z, w) M(R, x##y##z##w, \
    (JL_CCA_T##x, JL_CCA_T##y, JL_CCA_T##z, JL_CCA_T##w), \
    (JL_CCA_A(x, 0), JL_CCA_A(y, 1), JL_CCA_A(z, 2), JL_CCA_A(w, 3)), \
    15 + (x | y << 1 | z << 2 | w << 3))
#define JL_CCA_5(M, R, x, y, z, w, v) M(R, x##y##z##w##v, \
    (JL_CCA_T##x, JL_CCA_T##y, JL_CCA_T##z, JL_CCA_T##w, JL_CCA_T##v), \
    (JL_CCA_A(x, 0), JL_CCA_A(y, 1), JL_CCA_A(z, 2), JL_CCA_A(w, 3), JL_CCA_A(v, 4)), \
    31 + (x | y << 1 | z << 2 | w << 3 | v << 4))
#define JL_CCA_6(M, R, x, y, z, w, v, u) M(R, x##y##z##w##v##u, \
    (JL_CCA_T##x, JL_CCA_T##y, JL_CCA_T##z, JL_CCA_T##w, JL_CCA_T##v, JL_CCA_T##u), \
    (JL_CCA_A(x, 0), JL_CCA_A(y, 1), JL_CCA_A(z, 2), JL_CCA_A(w, 3), JL_CCA_A(v, 4), JL_CCA_A(u, 5)), \
    63 + (x | y << 1 | z << 2 | w << 3 | v << 4 | u << 5))
#define JL_CCA_7(M, R, x, y, z, w, v, u, t) M(R, x##y##z##w##v##u##t, \
    (JL_CCA_T##x, JL_CCA_T##y, JL_CCA_T##z, JL_CCA_T##w, JL_CCA_T##v, JL_CCA_T##u, JL_CCA_T##t), \
    (JL_CCA_A(x, 0), JL_CCA_A(y, 1), JL_CCA_A(z, 2), JL_CCA_A(w, 3), JL_CCA_A(v, 4), JL_CCA_A(u, 5), \
     JL_CCA_A(t, 6)), \
    127 + (x | y << 1 | z << 2 | w << 3 | v << 4 | u << 5 | t << 6))
#define JL_CCA_8(M, R, x, y, z, w, v, u, t, s) M(R, x##y##z##w##v##u##t##s, \
    (JL_CCA_T##x, JL_CCA_T##y, JL_CCA_T##z, JL_CCA_T##w, JL_CCA_T##v, JL_CCA_T##u, JL_CCA_T##t, \
     JL_CCA_T##s), \
    (JL_CCA_A(x, 0), JL_CCA_A(y, 1), JL_CCA_A(z, 2), JL_CCA_A(w, 3), JL_CCA_A(v, 4), JL_CCA_A(u, 5), \
     JL_CCA_A(t, 6), JL_CCA_A(s, 7)), \
    255 + (x | y << 1 | z << 2 | w << 3 | v << 4 | u << 5 | t << 6 | s << 7))
#define JL_CCA_NSIGS 511

// each level enumerates both classes of one more argument (a macro cannot
// expand inside its own expansion, hence one per level)
#define JL_CCA_EACH1(F, ...) F(__VA_ARGS__, 0) F(__VA_ARGS__, 1)
#define JL_CCA_EACH2(F, ...) JL_CCA_EACH1(F, __VA_ARGS__, 0) JL_CCA_EACH1(F, __VA_ARGS__, 1)
#define JL_CCA_EACH3(F, ...) JL_CCA_EACH2(F, __VA_ARGS__, 0) JL_CCA_EACH2(F, __VA_ARGS__, 1)
#define JL_CCA_EACH4(F, ...) JL_CCA_EACH3(F, __VA_ARGS__, 0) JL_CCA_EACH3(F, __VA_ARGS__, 1)
#define JL_CCA_EACH5(F, ...) JL_CCA_EACH4(F, __VA_ARGS__, 0) JL_CCA_EACH4(F, __VA_ARGS__, 1)
#define JL_CCA_EACH6(F, ...) JL_CCA_EACH5(F, __VA_ARGS__, 0) JL_CCA_EACH5(F, __VA_ARGS__, 1)
#define JL_CCA_EACH7(F, ...) JL_CCA_EACH6(F, __VA_ARGS__, 0) JL_CCA_EACH6(F, __VA_ARGS__, 1)
#define JL_CCA_EACH8(F, ...) JL_CCA_EACH7(F, __VA_ARGS__, 0) JL_CCA_EACH7(F, __VA_ARGS__, 1)
#define JL_CCA_ALL(M, R) \
    JL_CCA_0(M, R) \
    JL_CCA_EACH1(JL_CCA_1, M, R) \
    JL_CCA_EACH2(JL_CCA_2, M, R) \
    JL_CCA_EACH3(JL_CCA_3, M, R) \
    JL_CCA_EACH4(JL_CCA_4, M, R) \
    JL_CCA_EACH5(JL_CCA_5, M, R) \
    JL_CCA_EACH6(JL_CCA_6, M, R) \
    JL_CCA_EACH7(JL_CCA_7, M, R) \
    JL_CCA_EACH8(JL_CCA_8, M, R)

JL_CCA_ALL(JL_CCA_DEFINE, V)
JL_CCA_ALL(JL_CCA_DEFINE, I)
JL_CCA_ALL(JL_CCA_DEFINE, L)

static const jl_ccall_adapter_t jl_cca_table[3][JL_CCA_NSIGS] = {
    { JL_CCA_ALL(JL_CCA_ENTRY, V) },
    { JL_CCA_ALL(JL_CCA_ENTRY, I) },
    { JL_CCA_ALL(JL_CCA_ENTRY, L) },
};

enum { JL_CCA_CLASS_I32 = 0, JL_CCA_CLASS_I64 = 1 };
#define JL_CCA_CLASS_PTR (sizeof(void*) == 8 ? JL_CCA_CLASS_I64 : JL_CCA_CLASS_I32)

static int jl_interp_ccall_is_float(jl_value_t *t) JL_NOTSAFEPOINT
{
    return t == (jl_value_t*)jl_float16_type || t == (jl_value_t*)jl_bfloat16_type ||
           t == (jl_value_t*)jl_float32_type || t == (jl_value_t*)jl_float64_type;
}

// Types the C ABI passes as a pointer to the Julia object, as in
// _julia_struct_to_llvm: kinds, abstract and union types, arrays, memory and
// objects of opaque layout. Other struct types, mutable or not, are aggregates.
static int jl_interp_ccall_isboxed(jl_value_t *t) JL_NOTSAFEPOINT
{
    if (t == (jl_value_t*)jl_any_type || jl_is_kind(t) || jl_is_uniontype(t))
        return 1;
    if (!jl_is_datatype(t))
        return 0;
    jl_datatype_t *dt = (jl_datatype_t*)t;
    if (jl_is_abstracttype(dt) || jl_is_array_type(dt) || jl_is_genericmemory_type(dt))
        return 1;
    return jl_is_structtype(dt) && dt->layout && jl_is_layout_opaque(dt->layout);
}

enum { JL_CCA_KIND_INT, JL_CCA_KIND_PTR, JL_CCA_KIND_BOXED };

// The class of a C value of Julia type `t` and how it is represented, or -1
// for a type no adapter accepts: floating point, aggregates, and integers
// wider than 64 bits.
static int jl_interp_ccall_class(jl_value_t *t, int *kind) JL_NOTSAFEPOINT
{
    if (jl_is_cpointer_type(t)) {
        *kind = JL_CCA_KIND_PTR;
        return JL_CCA_CLASS_PTR;
    }
    if (jl_is_primitivetype(t) && jl_is_concrete_type(t) && !jl_interp_ccall_is_float(t)) {
        *kind = JL_CCA_KIND_INT;
        size_t sz = jl_datatype_size(t);
        if (sz == 1 || sz == 2 || sz == 4)
            return JL_CCA_CLASS_I32;
        if (sz == 8)
            return JL_CCA_CLASS_I64;
        return -1;
    }
    if (jl_interp_ccall_isboxed(t)) {
        *kind = JL_CCA_KIND_BOXED;
        return JL_CCA_CLASS_PTR;
    }
    return -1;
}

static void JL_NORETURN jl_interp_ccall_unsupported(const char *what, jl_value_t *t)
{
    jl_value_t *u = jl_unwrap_unionall(t);
    if (!jl_is_datatype(u))
        jl_errorf("ccall in interpreted code: %s of a type with unknown parameters is not supported", what);
    jl_errorf("ccall in interpreted code: %s of type %s is not supported", what,
              jl_symbol_name(((jl_datatype_t*)u)->name->name));
}

// Whether a value of primitive type `t` narrower than 32 bits is sign-extended.
// Core.Signed is looked up while boot.jl runs, before jl_signed_type is set.
static int jl_interp_ccall_signed(jl_value_t *t)
{
    jl_value_t *signed_type = (jl_value_t*)jl_signed_type;
    if (signed_type == NULL)
        signed_type = jl_get_global(jl_core_module, jl_symbol("Signed"));
    return signed_type != NULL && jl_subtype(t, signed_type);
}

static int jl_interp_ccall_arg(jl_value_t *t, jl_value_t *v, uint64_t *slot)
{
    if (jl_is_abstract_ref_type(t)) {
        // the lowered argument of a Ref{T} parameter is the Ptr unsafe_convert made
        if (!jl_is_cpointer(v))
            jl_type_error("ccall argument", (jl_value_t*)jl_voidpointer_type, v);
        *slot = (uint64_t)(uintptr_t)jl_unbox_voidpointer(v);
        return JL_CCA_CLASS_PTR;
    }
    int kind;
    int cls = jl_interp_ccall_class(t, &kind);
    if (cls < 0)
        jl_interp_ccall_unsupported("an argument", t);
    int checkable = !jl_has_free_typevars(t);
    if (kind == JL_CCA_KIND_BOXED) {
        if (checkable && !jl_isa(v, t))
            jl_type_error("ccall argument", t, v);
        *slot = (uint64_t)(uintptr_t)v;
        return cls;
    }
    if (kind == JL_CCA_KIND_PTR) {
        if (checkable ? !jl_isa(v, t) : !jl_is_cpointer(v))
            jl_type_error("ccall argument", t, v);
        *slot = (uint64_t)(uintptr_t)jl_unbox_voidpointer(v);
        return cls;
    }
    if (!jl_isa(v, t))
        jl_type_error("ccall argument", t, v);
    const void *p = jl_data_ptr(v);
    switch (jl_datatype_size(t)) {
    case 1: *slot = jl_interp_ccall_signed(t) ? (uint64_t)(int64_t)*(const int8_t*)p : *(const uint8_t*)p; break;
    case 2: *slot = jl_interp_ccall_signed(t) ? (uint64_t)(int64_t)*(const int16_t*)p : *(const uint16_t*)p; break;
    case 4: *slot = *(const uint32_t*)p; break;
    default: *slot = *(const uint64_t*)p; break;
    }
    return cls;
}

// Runtime functions that Base and the compiler call with more arguments, or
// other argument classes, than the adapters take, called directly. `kinds`
// is the C prototype: 'a' an object (declared Any), 'i' int32_t, 'u' size_t
// (UInt), 'w' uint32_t, 'd' double; the declared types must match it. A
// function with `returns_object` returns a Julia object, the others nothing.
JL_DLLEXPORT void jl_fill_codeinst(jl_code_instance_t *codeinst, jl_value_t *rettype, jl_value_t *exctype,
        jl_value_t *inferred_const, jl_value_t *inferred, int32_t const_flags, size_t min_world,
        size_t max_world, uint32_t effects, jl_value_t *analysis_results, double time_infer_total,
        double time_infer_cache_saved, double time_infer_self, jl_debuginfo_t *di, jl_svec_t *edges);
JL_DLLEXPORT jl_opaque_closure_t *jl_new_opaque_closure_from_code_info(jl_tupletype_t *argt,
        jl_value_t *rt_lb, jl_value_t *rt_ub, jl_module_t *mod, jl_code_info_t *ci, int lineno,
        jl_value_t *file, int nargs, int isva, jl_value_t *env, int do_compile, int isinferred);

#define JL_DA(i) args[i]
#define JL_DI(i) jl_unbox_int32(args[i])
#define JL_DU(i) jl_unbox_ulong(args[i])
#define JL_DW(i) jl_unbox_uint32(args[i])
#define JL_DD(i) jl_unbox_float64(args[i])

static jl_value_t *jl_interp_fill_codeinst(jl_value_t **args)
{
    jl_fill_codeinst((jl_code_instance_t*)JL_DA(0), JL_DA(1), JL_DA(2), JL_DA(3), JL_DA(4), JL_DI(5),
                     JL_DU(6), JL_DU(7), JL_DW(8), JL_DA(9), JL_DD(10), JL_DD(11), JL_DD(12),
                     (jl_debuginfo_t*)JL_DA(13), (jl_svec_t*)JL_DA(14));
    return NULL;
}
static jl_value_t *jl_interp_new_codeinst(jl_value_t **args)
{
    return (jl_value_t*)jl_new_codeinst((jl_method_instance_t*)JL_DA(0), JL_DA(1), JL_DA(2), JL_DA(3),
                                        JL_DA(4), JL_DA(5), JL_DI(6), JL_DU(7), JL_DU(8), JL_DW(9),
                                        JL_DA(10), (jl_debuginfo_t*)JL_DA(11), (jl_svec_t*)JL_DA(12));
}
static jl_value_t *jl_interp_new_opaque_closure(jl_value_t **args)
{
    return (jl_value_t*)jl_new_opaque_closure_from_code_info(
        (jl_tupletype_t*)JL_DA(0), JL_DA(1), JL_DA(2), (jl_module_t*)JL_DA(3), (jl_code_info_t*)JL_DA(4),
        JL_DI(5), JL_DA(6), JL_DI(7), JL_DI(8), JL_DA(9), JL_DI(10), JL_DI(11));
}

typedef struct {
    void *function;
    const char *kinds;
    int returns_object;
    jl_value_t *(*call)(jl_value_t **args);
} jl_interp_direct_call_t;

static const jl_interp_direct_call_t jl_interp_direct_calls[] = {
    {(void*)&jl_fill_codeinst, "aaaaaiuuwadddaa", 0, jl_interp_fill_codeinst},
    {(void*)&jl_new_codeinst, "aaaaaaiuuwaaa", 1, jl_interp_new_codeinst},
    {(void*)&jl_new_opaque_closure_from_code_info, "aaaaaiaiiaii", 1, jl_interp_new_opaque_closure},
};

static jl_datatype_t *jl_interp_direct_type(char kind) JL_NOTSAFEPOINT
{
    switch (kind) {
    case 'i': return jl_int32_type;
    case 'u': return jl_ulong_type;
    case 'w': return jl_uint32_type;
    case 'd': return jl_float64_type;
    default: return NULL;
    }
}

// The direct call of the runtime function at `f`, or NULL
static const jl_interp_direct_call_t *jl_interp_direct_call(void *f) JL_NOTSAFEPOINT
{
    for (size_t k = 0; k < sizeof(jl_interp_direct_calls) / sizeof(jl_interp_direct_calls[0]); k++) {
        if (jl_interp_direct_calls[k].function == f)
            return &jl_interp_direct_calls[k];
    }
    return NULL;
}

// The type an object result is declared to have (Any, Ref{T} or a type passed
// as an object), or NULL if the declaration does not take an object.
static jl_value_t *jl_interp_object_result_type(jl_value_t *rt) JL_NOTSAFEPOINT
{
    if (jl_is_abstract_ref_type(rt))
        return jl_tparam0(jl_unwrap_unionall(rt));
    return jl_interp_ccall_isboxed(rt) ? rt : NULL;
}

static jl_value_t *jl_interp_ccall_direct(const jl_interp_direct_call_t *d, const char *name, jl_value_t *rt,
                                          jl_value_t *at, int gc_safe, jl_value_t **args)
{
    if (gc_safe)
        jl_errorf("ccall: %s is a Julia runtime function and cannot be called gc_safe", name);
    jl_value_t *declared = NULL;
    if (rt != (jl_value_t*)jl_nothing_type) {
        declared = d->returns_object ? jl_interp_object_result_type(rt) : NULL;
        if (declared == NULL)
            jl_errorf("ccall: %s returns %s, which the declared result type does not take", name,
                      d->returns_object ? "an object" : "nothing");
    }
    size_t n = jl_svec_len(at);
    if (strlen(d->kinds) != n)
        jl_errorf("ccall: %s takes %d arguments, the call has %d", name, (int)strlen(d->kinds), (int)n);
    for (size_t i = 0; i < n; i++) {
        jl_datatype_t *t = jl_interp_direct_type(d->kinds[i]);
        jl_value_t *ti = jl_svecref(at, i);
        int ok = t == NULL ? ti == (jl_value_t*)jl_any_type
                           : ti == (jl_value_t*)t && jl_typeis(args[i], t);
        if (!ok)
            jl_errorf("ccall: argument %d of %s does not have the type of its C parameter", (int)i + 1, name);
    }
    jl_value_t *r = d->call(args);
    if (declared == NULL)
        return jl_nothing;
    JL_GC_PUSH1(&r);
    if (r == NULL)
        jl_errorf("ccall: %s returned NULL", name);
    if (!jl_has_free_typevars(declared) && !jl_isa(r, declared))
        jl_type_error("ccall result", declared, r);
    JL_GC_POP();
    return r;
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
// of a linked library. A call whose type cannot be checked is an error.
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
    // nreq is 0 for a fixed-arity callee, else the count of required
    // arguments. A call with no variable arguments is made as fixed-arity
    // (Base declares some fixed-arity callees this way) once the callee's wasm
    // type shows that it is.
    if (nreq != 0 && nreq != ncargs)
        jl_errorf("ccall in interpreted code: %s is called with variable arguments, which is not supported", what);
    const char *sig;
    void *f = jl_interp_ccall_resolve(target, name, &sig);
    const jl_interp_direct_call_t *direct = jl_interp_direct_call(f);
    if (direct != NULL)
        return jl_interp_ccall_direct(direct, what, rt, at, gc_safe, args);
    if (ncargs > JL_INTERP_CCALL_MAXARGS)
        jl_errorf("ccall in interpreted code: %s has %d arguments, at most %d are supported",
                  what, (int)ncargs, JL_INTERP_CCALL_MAXARGS);

    uint64_t a[JL_INTERP_CCALL_MAXARGS + 1];
    unsigned mask = 0;
    for (size_t i = 0; i < ncargs; i++)
        mask |= (unsigned)jl_interp_ccall_arg(jl_svecref(at, i), args[i], &a[i]) << i;
    int ret;
    int rkind = JL_CCA_KIND_BOXED;
    if (rt == (jl_value_t*)jl_nothing_type) {
        ret = 0;
    }
    else if (jl_is_abstract_ref_type(rt)) {
        ret = JL_CCA_CLASS_PTR == JL_CCA_CLASS_I32 ? 1 : 2;
    }
    else {
        int cls = jl_interp_ccall_class(rt, &rkind);
        if (cls < 0 || (rkind != JL_CCA_KIND_BOXED && jl_has_free_typevars(rt)))
            jl_interp_ccall_unsupported("a result", rt);
        ret = cls == JL_CCA_CLASS_I32 ? 1 : 2;
    }

    // The declared wasm type must be the callee's: a call of another type
    // traps. A result declared as nothing may be one the callee returns, which
    // is then dropped, as C allows.
    char want[JL_INTERP_CCALL_MAXARGS + 2];
    want[0] = ret == 0 ? 'v' : ret == 1 ? 'i' : 'j';
    for (size_t i = 0; i < ncargs; i++)
        want[i + 1] = (mask >> i) & 1 ? 'j' : 'i';
    want[ncargs + 1] = '\0';
    size_t siglen = strlen(sig);
    if (siglen == 0)
        jl_errorf("ccall in interpreted code: the wasm type of %s is not known, so the call cannot be checked", what);
    if (sig[siglen - 1] == '.')
        jl_errorf("ccall in interpreted code: %s is variadic, which is not supported", what);
    int dropped = ret == 0 && (sig[0] == 'i' || sig[0] == 'j');
    if (strcmp(sig + 1, want + 1) != 0 || (sig[0] != want[0] && !dropped))
        jl_errorf("ccall: %s has the wasm type %s, the call has %s", what, sig, want);
    int cret = sig[0] == 'v' ? 0 : sig[0] == 'i' ? 1 : 2;
    jl_ccall_adapter_t adapter = jl_cca_table[cret][((1u << ncargs) - 1) + mask];

    jl_task_t *ct = jl_current_task;
    int8_t gc_state = 0;
    if (gc_safe)
        gc_state = jl_gc_safe_enter(ct->ptls);
    uint64_t r = adapter(f, a);
    if (gc_safe)
        jl_gc_safe_leave(ct->ptls, gc_state);

    if (ret == 0)
        return jl_nothing;
    if (rkind == JL_CCA_KIND_BOXED) {
        jl_value_t *v = (jl_value_t*)(uintptr_t)r;
        if (v == NULL)
            jl_error("ccall: a result of object type is NULL");
        return v;
    }
    // little-endian: the low bytes of the result hold the value
    return jl_new_bits(rt, &r);
}

jl_value_t *jl_interpret_cfunction(jl_value_t *fobj, jl_value_t *rt, jl_value_t *at)
{
    (void)fobj; (void)rt; (void)at;
    // Removed by the W1 follow-up that adds callback adapters: a C function
    // that calls Julia needs code made for its signature, an adapter table in
    // the other direction plus a closure environment for callables that are
    // not singletons.
    jl_error("`@cfunction` in interpreted code is not supported on this platform yet");
}
#endif

void jl_init_runtime_ccall(void)
{
    JL_MUTEX_INIT(&libmap_lock, "libmap_lock");
    strhash_new(&libMap, 16);
    uv_mutex_init(&trampoline_lock);
}
