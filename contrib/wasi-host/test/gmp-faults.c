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

int main(int argc, char **argv)
{
    libsupport_init();
    assert(argc == 2);
    jl_options.compile_enabled = JL_OPTIONS_COMPILE_MIN;
    jl_options.handle_signals = JL_OPTIONS_HANDLE_SIGNALS_ON;
    jl_init_((jl_image_buf_t){ JL_IMAGE_KIND_NONE });
    assert(jl_diverror_exception);
    fprintf(stderr, "before %s\n", argv[1]);
    mpz_t x, zero, z;
    mpz_init_set_si(x, -1);
    mpz_init(zero);
    mpz_init(z);
    int caught = 0;
    JL_TRY {
        if (!strcmp(argv[1], "div"))
            mpz_tdiv_q(z, x, zero);
        else if (!strcmp(argv[1], "rem"))
            mpz_fdiv_r(z, x, zero);
        else if (!strcmp(argv[1], "powm"))
            mpz_powm(z, x, x, zero);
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
    mpz_clears(x, zero, z, NULL);
    printf("DivideError=%d\n", caught);
    return caught ? 0 : 1;
}
