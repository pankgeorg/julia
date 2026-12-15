/* This file is a part of Julia. License is MIT: https://julialang.org/license */
/*
 * libblastrampoline's public interface for a static WebAssembly module, where no
 * library can be loaded at run time and a call cannot jump through a pointer of
 * unknown type. Its exported BLAS and LAPACK functions are the generated
 * adapters to the one BLAS library linked into the module (lbt_wasi_adapters.c),
 * which this file reports as forwarded once lbt_forward names it. Any other
 * library cannot be forwarded to, and setting a forward is refused.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <openblas_config.h>
#include "libblastrampoline.h"
#include "exported_funcs.inc"
#include "lbt_wasi_forwards.h"

#ifndef LBT_WASI_BACKEND
#error "LBT_WASI_BACKEND names the linked BLAS library"
#endif

#define LBT_WASI_NAME(name, index) #name,
const char *const exported_func_names[] = {
    EXPORTED_FUNCS(LBT_WASI_NAME)
    NULL
};
#define LBT_WASI_COUNT(name, index) + 1
#define NUM_EXPORTED_FUNCS (0 EXPORTED_FUNCS(LBT_WASI_COUNT))
#define LBT_WASI_FORWARD_BYTES (NUM_EXPORTED_FUNCS / 8 + 1)

int openblas_get_num_threads(void);
void openblas_set_num_threads(int num_threads);

static lbt_library_info_t *loaded_libs[2];
static lbt_library_info_t backend;
static uint8_t active_forwards[LBT_WASI_FORWARD_BYTES];
static lbt_config_t config = { loaded_libs, 0, (const char **)exported_func_names, NUM_EXPORTED_FUNCS };
static const void *default_func;

LBT_DLLEXPORT const lbt_config_t *lbt_get_config(void)
{
    return &config;
}

static int is_backend(const char *libname)
{
    const char *base = strrchr(libname, '/');
    base = base ? base + 1 : libname;
    size_t n = strlen(LBT_WASI_BACKEND);
    return strncmp(base, LBT_WASI_BACKEND, n) == 0 &&
           (base[n] == '\0' || base[n] == '.' || strncmp(base + n, "64_", 3) == 0);
}

LBT_DLLEXPORT int32_t lbt_forward(const char *libname, int32_t clear, int32_t verbose, const char *suffix_hint)
{
    (void)clear;
    (void)suffix_hint;
    if (libname == NULL || !is_backend(libname)) {
        fprintf(stderr, "libblastrampoline: cannot forward to %s: only the BLAS library linked into this module (%s) is available\n",
                libname ? libname : "(null)", LBT_WASI_BACKEND);
        return 0;
    }
    memset(active_forwards, 0, sizeof(active_forwards));
    for (size_t i = 0; i < lbt_wasi_nforwards; i++)
        LBT_BITFIELD_SET(active_forwards, lbt_wasi_forwards[i].index);
    free(backend.libname);
    backend.libname = strdup(libname);
    backend.handle = NULL;
    backend.suffix = "";
    backend.active_forwards = active_forwards;
    backend.interface = sizeof(blasint) == 8 ? LBT_INTERFACE_ILP64 : LBT_INTERFACE_LP64;
    backend.complex_retstyle = LBT_COMPLEX_RETSTYLE_NORMAL;
    backend.f2c = LBT_F2C_PLAIN;
    backend.cblas = LBT_CBLAS_CONFORMANT;
    loaded_libs[0] = &backend;
    if (verbose)
        printf("libblastrampoline: %zu functions of the linked %s\n", lbt_wasi_nforwards, LBT_WASI_BACKEND);
    return (int32_t)lbt_wasi_nforwards;
}

LBT_DLLEXPORT const void *lbt_get_forward(const char *symbol_name, int32_t interface, int32_t f2c)
{
    if (loaded_libs[0] == NULL || interface != backend.interface || f2c != LBT_F2C_PLAIN)
        return NULL;
    for (size_t i = 0; i < lbt_wasi_nforwards; i++) {
        if (strcmp(exported_func_names[lbt_wasi_forwards[i].index], symbol_name) == 0)
            return lbt_wasi_forwards[i].address;
    }
    return NULL;
}

LBT_DLLEXPORT int32_t lbt_set_forward(const char *symbol_name, const void *addr, int32_t interface,
                                      int32_t complex_retstyle, int32_t f2c, int32_t verbose)
{
    (void)addr; (void)interface; (void)complex_retstyle; (void)f2c;
    if (verbose)
        fprintf(stderr, "libblastrampoline: cannot set the forward of %s in a static module\n", symbol_name);
    return -1;
}

LBT_DLLEXPORT int32_t lbt_set_forward_by_index(int32_t symbol_idx, const void *addr, int32_t interface,
                                               int32_t complex_retstyle, int32_t f2c, int32_t verbose)
{
    if (symbol_idx < 0 || symbol_idx >= NUM_EXPORTED_FUNCS)
        return -1;
    return lbt_set_forward(exported_func_names[symbol_idx], addr, interface, complex_retstyle, f2c, verbose);
}

LBT_DLLEXPORT int32_t lbt_get_num_threads(void)
{
    return openblas_get_num_threads();
}

LBT_DLLEXPORT void lbt_set_num_threads(int32_t num_threads)
{
    openblas_set_num_threads(num_threads);
}

LBT_DLLEXPORT void lbt_register_thread_interface(const char *getter, const char *setter)
{
    (void)getter;
    (void)setter;
}

LBT_DLLEXPORT void lbt_default_func_print_error(void)
{
    fprintf(stderr, "libblastrampoline: a BLAS or LAPACK function was called that the linked library does not provide\n");
}

LBT_DLLEXPORT void lbt_default_func_print_error_and_exit(void)
{
    lbt_default_func_print_error();
    exit(1);
}

LBT_DLLEXPORT const void *lbt_get_default_func(void)
{
    return default_func ? default_func : (const void *)&lbt_default_func_print_error;
}

LBT_DLLEXPORT void lbt_set_default_func(const void *addr)
{
    default_func = addr;
}

LBT_DLLEXPORT uint8_t lbt_get_use_deepbind(void)
{
    return 0;
}
