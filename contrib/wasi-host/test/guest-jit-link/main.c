// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"
#include "julia_internal.h"

#ifdef CHECK_RUNTIME_CODEGEN
extern int check_runtime_methods(int argc, char **argv);
#endif

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    libsupport_init();
    jl_parse_opts(&argc, &argv);
    jl_init_(jl_preload_sysimg(""));
    puts("staged Julia image booted");
    int status = 0;
#ifdef CHECK_RUNTIME_CODEGEN
    status = check_runtime_methods(argc, argv);
#endif
    jl_atexit_hook(status);
    return status;
}
