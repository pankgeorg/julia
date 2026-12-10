// This file is a part of Julia. License is MIT: https://julialang.org/license

// The C side of the foreign-call fixture: callees that check every value they receive
// (each wrong one counts in jf_failures) and callers of Julia callbacks. Compiled for the
// target by its Clang; the ABI of each function is Clang's.

#ifndef JITFFI_H
#define JITFFI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern int64_t jf_failures;
extern int64_t jf_counter;
extern const char jf_version[];

int64_t jf_add(int64_t a, int64_t b);
double jf_fma(double a, double b, double c);
float jf_halve(float x);
int32_t jf_i32(int32_t x);
int8_t jf_neg8(int8_t x);
uint8_t jf_flip8(uint8_t x);
int16_t jf_neg16(int16_t x);
uint16_t jf_flip16(uint16_t x);
bool jf_not(bool b);
size_t jf_strlen(const char *s);
void jf_store(int64_t *p, int64_t v);
int64_t jf_sum(const int64_t *p, size_t n);
int64_t jf_bump(void);
int64_t jf_bump_by(int64_t k);

typedef struct { double d; } jf_s1;
typedef struct { int32_t a, b; } jf_s2;
typedef struct { int64_t a, b, c; double d; } jf_big;
typedef struct { int64_t a; __int128 b; } jf_l128;
typedef struct { int8_t a; int64_t b; int8_t c; } jf_pad;

double jf_s1_get(jf_s1 s);
jf_s1 jf_s1_make(double d);
int64_t jf_s2_sum(jf_s2 s);
jf_s2 jf_s2_swap(jf_s2 s);
jf_big jf_big_scale(jf_big x, int64_t k);
__int128 jf_i128_mul(__int128 a, __int128 b);
int64_t jf_l128_check(jf_l128 s);
jf_l128 jf_l128_make(int64_t a, int64_t hi, uint64_t lo);
int64_t jf_pad_sum(jf_pad p);
int64_t jf_vsum(const char *format, ...);

int64_t jf_apply(int64_t (*f)(int64_t), int64_t x);
double jf_apply_dd(double (*f)(double, double), double a, double b);
jf_big jf_apply_big(jf_big (*f)(jf_big, int64_t), int64_t k);
__int128 jf_apply_i128(__int128 (*f)(__int128), __int128 x);
int8_t jf_apply_narrow(int8_t (*f)(int8_t, uint16_t), int8_t a, uint16_t b);
jf_l128 jf_apply_l128(jf_l128 (*f)(jf_l128), int64_t a);
void jf_sort(int64_t *p, size_t n, int (*compare)(const void *, const void *));
int64_t jf_apply_frame(int64_t (*f)(int64_t), int64_t x);
int64_t jf_frames_entered(void);
int64_t jf_frames_left(void);
uintptr_t jf_stack_pointer(void);
int64_t jf_suspend(int64_t *p);
int64_t jf_apply_loop(int64_t (*f)(int64_t), int64_t n);
// A function of jf_add's type at another address; one with no parameters and a
// scalar result; and a vector of four float, which wasm without SIMD passes as
// four f32.
int64_t jf_add_alt(int64_t a, int64_t b);
int jf_tick(void);
typedef float jf_v4 __attribute__((vector_size(16)));
float jf_v4sum(jf_v4 v);

typedef struct { int32_t value; } jf_width_i32;
typedef struct { int64_t value; } jf_width_i64;
jf_width_i32 jf_width_vector(int32_t x);
jf_width_i64 jf_width_wrapped(jf_width_i64 x);
void jf_width_wide(long double x);
int64_t jf_width_integer(int64_t x);
int jf_width_declared(void);
int jf_width_calls(void);

#endif
