// This file is a part of Julia. License is MIT: https://julialang.org/license

#define EXCEPTION(name, params, args) \
    __attribute__((import_module("env"), import_name("__wrap_" #name))) void trigger_##name params; \
    void __wrap_##name params { trigger_##name args; }
EXCEPTION(__gmp_divide_by_zero, (void), ())
EXCEPTION(__gmp_sqrt_of_negative, (void), ())
EXCEPTION(__gmp_overflow_in_mpz, (void), ())
EXCEPTION(__gmp_exception, (int error_bit), (error_bit))
EXCEPTION(__gmp_invalid_operation, (void), ())
