// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"
#include "julia_internal.h"
#include <assert.h>
#include <gmp.h>
#include <mpfr.h>
#include <string.h>

void libsupport_init(void);
void jl_init_(jl_image_buf_t);
void __gmp_overflow_in_mpz(void);
void __gmp_exception(int);
void mpfr_assert_fail(const char *, int, const char *);

void *jl_image_pointers[6];
void *jl_image_unpack;
uint32_t jl_system_image_checksum;
const char jl_system_image_data[1];
size_t jl_system_image_size;

static size_t live_bytes;

static void *counted_alloc(size_t size)
{
    void *p = jl_gc_counted_malloc(size);
    live_bytes += size;
    return p;
}

static void *counted_realloc(void *old, size_t old_size, size_t size)
{
    void *p = jl_gc_counted_realloc_with_old_size(old, old_size, size);
    live_bytes = live_bytes - old_size + size;
    return p;
}

static void counted_free(void *p, size_t size)
{
    live_bytes -= size;
    jl_gc_counted_free_with_size(p, size);
}

int main(int argc, char **argv)
{
    libsupport_init();
    assert(argc == 2);
    jl_options.compile_enabled = JL_OPTIONS_COMPILE_MIN;
    jl_options.handle_signals = JL_OPTIONS_HANDLE_SIGNALS_ON;
    jl_init_((jl_image_buf_t){ JL_IMAGE_KIND_NONE });
    assert(jl_diverror_exception);
    fprintf(stderr, "before %s\n", argv[1]);
    mp_set_memory_functions(counted_alloc, counted_realloc, counted_free);
    mpz_t x, divisor, z;
    mpz_init_set_si(x, -1);
    mpz_init(divisor);
    mpz_init(z);
    int invert_failure = !strcmp(argv[1], "invert-failure");
    if (invert_failure) {
        mpz_set_ui(x, 2);
        mpz_setbit(divisor, 8 * 0x8000);
    }
    size_t before = live_bytes;
    int caught = 0;
    JL_TRY {
        if (!strcmp(argv[1], "div"))
            mpz_tdiv_q(z, x, divisor);
        else if (!strcmp(argv[1], "rem"))
            mpz_fdiv_r(z, x, divisor);
        else if (!strcmp(argv[1], "powm"))
            mpz_powm(z, x, x, divisor);
        else if (invert_failure) {
            mp_limb_t minus_one = 1;
            mpz_t exponent;
            mpz_roinit_n(exponent, &minus_one, -1);
            mpz_powm(z, x, exponent, divisor);
        }
        else if (!strcmp(argv[1], "sqrt"))
            mpz_sqrt(z, x);
        else if (!strcmp(argv[1], "overflow"))
            __gmp_overflow_in_mpz();
        else if (!strcmp(argv[1], "exception"))
            __gmp_exception(GMP_ERROR_INVALID_ARGUMENT);
        else if (!strcmp(argv[1], "mpfr-assert"))
            mpfr_assert_fail(__FILE__, __LINE__, "fixture");
        else
            abort();
    }
    JL_CATCH {
        caught = jl_current_exception(jl_current_task) == jl_diverror_exception;
    }
    size_t after = live_bytes;
    mpz_clears(x, divisor, z, NULL);
    printf("DivideError=%d\n", caught);
    if (invert_failure)
        printf("GMP live bytes before=%zu after=%zu after_clear=%zu\n", before, after, live_bytes);
    return caught && (!invert_failure || (before == after && live_bytes == 0)) ? 0 : 1;
}
