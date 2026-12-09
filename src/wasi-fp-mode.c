// This file is a part of Julia. License is MIT: https://julialang.org/license

// The compiler-rt soft-float ABI uses 0 for round-to-nearest, ties-to-even.
// WebAssembly has fixed rounding and no floating-point exception flags.
__attribute__((weak)) int __fe_getround(void)
{
    return 0;
}

__attribute__((weak)) int __fe_raise_inexact(void)
{
    return 0;
}
