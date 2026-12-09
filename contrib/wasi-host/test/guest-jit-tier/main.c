// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"
#include "julia_internal.h"

extern int check_jit_tier(int argc, char **argv);

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    libsupport_init();
    jl_parse_opts(&argc, &argv);
    uint64_t start = jl_hrtime();
    jl_init_(jl_preload_sysimg(""));
    printf("boot: %.1f ms\n", (jl_hrtime() - start) / 1e6);
    int status = check_jit_tier(argc, argv);
    jl_atexit_hook(status);
    return status;
}
