// This file is a part of Julia. License is MIT: https://julialang.org/license

// The entry-cost fixture without the tiering policy: the interpreter's and dispatch's hooks
// are unresolved, as in a build without a run-time compiler, and the compiler is never asked.

#include "julia.h"

extern int tier_entry_cost(int argc, char **argv);

int jl_wasm_tier_compile_codeinst(jl_code_instance_t *ci)
{
    (void)ci;
    return 0;
}

int check_jit_tier(int argc, char **argv)
{
    return tier_entry_cost(argc, argv);
}
