// This file is a part of Julia. License is MIT: https://julialang.org/license

// The fixture's entry points that Julia code calls (ffi.jl), as C declares them.

#ifndef JITFFI_DRIVER_H
#define JITFFI_DRIVER_H

#include <stdint.h>

int32_t jitffi_compile(void *signature);
const char *jitffi_symbol(void);
int64_t jitffi_stat(int32_t which);
int32_t jitffi_tier(void *signature);
int32_t jitffi_contains(const char *s, const char *part);
void jitffi_puts(const char *s);
int64_t jitffi_yields(void);

#endif
