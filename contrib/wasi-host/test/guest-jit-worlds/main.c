// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"
#include "julia_internal.h"

extern int check_jit_worlds(int argc, char **argv);

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    libsupport_init();
    jl_parse_opts(&argc, &argv);
    jl_init_(jl_preload_sysimg(""));
    int status = check_jit_worlds(argc, argv);
    jl_atexit_hook(status);
    return status;
}
