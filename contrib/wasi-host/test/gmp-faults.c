// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"
#include "julia_internal.h"
#include <assert.h>
#include <gmp.h>
#include <limits.h>
#include <math.h>
#include <mpfr.h>
#include <string.h>

void libsupport_init(void);
void jl_init_(jl_image_buf_t);
void jl_throw_out_of_memory_error(void);
void __gmp_overflow_in_mpz(void);
void __gmp_exception(int);
void mpfr_assert_fail(const char *, int, const char *);
void mpfr_abort_prec_max(void);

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
    mp_set_alloc_overflow_function(jl_throw_out_of_memory_error);
    mpz_t x, divisor, z;
    mpz_init_set_si(x, -1);
    mpz_init(divisor);
    mpz_init_set_ui(z, 17);
    int invert_failure = !strcmp(argv[1], "invert-failure");
    if (invert_failure) {
        mpz_set_ui(x, 2);
        mpz_setbit(divisor, 8 * 0x8000);
    }
    size_t before = live_bytes;
    gmp_errno = 0;
    int expected_errno = 0;
    if (!strcmp(argv[1], "sqrt") || !strcmp(argv[1], "root"))
        expected_errno = GMP_ERROR_SQRT_OF_NEGATIVE;
    else if (!strcmp(argv[1], "overflow"))
        expected_errno = GMP_ERROR_MPZ_OVERFLOW;
    else if (!strcmp(argv[1], "exception"))
        expected_errno = GMP_ERROR_INVALID_ARGUMENT;
    int alloc_overflow = !strcmp(argv[1], "alloc-overflow");
    jl_value_t *expected = alloc_overflow ? jl_memory_exception : jl_diverror_exception;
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
        else if (!strcmp(argv[1], "root"))
            mpz_root(z, x, 2);
        else if (!strcmp(argv[1], "overflow"))
            __gmp_overflow_in_mpz();
        else if (!strcmp(argv[1], "exception"))
            __gmp_exception(GMP_ERROR_INVALID_ARGUMENT);
        else if (!strcmp(argv[1], "set-nan"))
            mpz_set_d(z, NAN);
        else if (!strcmp(argv[1], "set-inf"))
            mpz_set_d(z, INFINITY);
        else if (!strcmp(argv[1], "mpf-init-nan")) {
            mpf_t f;
            mpf_init_set_d(f, NAN);
            mpf_clear(f);
        }
        else if (!strcmp(argv[1], "cmp-nan")) {
            volatile int result = mpz_cmp_d(x, NAN);
            (void)result;
        }
        else if (alloc_overflow) {
            mp_size_t limit = sizeof(mp_size_t) == sizeof(int) ? ULONG_MAX / GMP_NUMB_BITS : INT_MAX;
            mpz_realloc(z, limit + 1);
        }
        else if (!strcmp(argv[1], "mpfr-assert"))
            mpfr_assert_fail(__FILE__, __LINE__, "fixture");
        else if (!strcmp(argv[1], "mpfr-precision"))
            mpfr_abort_prec_max();
        else
            abort();
    }
    JL_CATCH {
        caught = jl_current_exception(jl_current_task) == expected;
    }
    size_t after = live_bytes;
    int state_ok = gmp_errno == expected_errno && mpz_cmp_ui(z, 17) == 0;
    mpz_add_ui(z, z, 25);
    int result_ok = mpz_cmp_ui(z, 42) == 0;
    mpz_clears(x, divisor, z, NULL);
    printf("%s=%d state_ok=%d next_ok=%d GMP live bytes before=%zu after=%zu after_clear=%zu\n",
           alloc_overflow ? "OutOfMemoryError" : "DivideError", caught, state_ok, result_ok,
           before, after, live_bytes);
    return caught && before == after && live_bytes == 0 && state_ok && result_ok ? 0 : 1;
}
