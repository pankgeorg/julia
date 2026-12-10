// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "jitffi.h"

#include <setjmp.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

int64_t jf_failures = 0;
int64_t jf_counter = 0;
const char jf_version[] = "jitffi 1";

static void want(int ok)
{
    if (!ok)
        jf_failures++;
}

int64_t jf_add(int64_t a, int64_t b) { return a + b; }
int64_t jf_add_alt(int64_t a, int64_t b) { return a + b; }
static int jf_ticks = 0;
int jf_tick(void) { return ++jf_ticks; }
float jf_v4sum(jf_v4 v) { return v[0] + v[1] + v[2] + v[3]; }
double jf_fma(double a, double b, double c) { return a * b + c; }
float jf_halve(float x) { return x / 2; }
int32_t jf_i32(int32_t x) { return x * 3; }

static int width_calls;
jf_width_i32 jf_width_vector(int32_t x) { ++width_calls; return (jf_width_i32){x}; }
jf_width_i64 jf_width_wrapped(jf_width_i64 x) { ++width_calls; return x; }
void jf_width_wide(long double x) { ++width_calls; }
int64_t jf_width_integer(int64_t x) { ++width_calls; return x; }
int jf_width_declared(void) { return ++width_calls; }
int jf_width_undeclared(void) { return ++width_calls; }
int jf_width_calls(void) { return width_calls; }

// A narrow argument arrives extended to 32 bits as its type says; the result is returned
// the same way and the caller must use only its low bits.
int8_t jf_neg8(int8_t x)
{
    volatile int32_t wide = x;
    want(wide >= -128 && wide <= 127);
    return (int8_t)-x;
}
uint8_t jf_flip8(uint8_t x)
{
    volatile uint32_t wide = x;
    want(wide <= 255);
    return (uint8_t)~x;
}
int16_t jf_neg16(int16_t x) { return (int16_t)-x; }
uint16_t jf_flip16(uint16_t x) { return (uint16_t)~x; }
bool jf_not(bool b) { return !b; }
size_t jf_strlen(const char *s) { return strlen(s); }
void jf_store(int64_t *p, int64_t v) { *p = v; }
int64_t jf_sum(const int64_t *p, size_t n)
{
    int64_t s = 0;
    for (size_t i = 0; i < n; i++)
        s += p[i];
    return s;
}
int64_t jf_bump(void) { return ++jf_counter; }
int64_t jf_bump_by(int64_t k) { return jf_counter += k; }

double jf_s1_get(jf_s1 s) { return s.d * 2; }
jf_s1 jf_s1_make(double d) { return (jf_s1){d + 0.5}; }
int64_t jf_s2_sum(jf_s2 s) { return (int64_t)s.a * 1000 + s.b; }
jf_s2 jf_s2_swap(jf_s2 s) { return (jf_s2){s.b, s.a}; }

// The callee owns its copy of a by-value struct: it clobbers it, and the caller's value
// must be unchanged.
jf_big jf_big_scale(jf_big x, int64_t k)
{
    jf_big r = {x.a * k, x.b * k, x.c * k, x.d * k};
    want(((uintptr_t)&x) % _Alignof(jf_big) == 0);
    memset(&x, 0x5a, sizeof x);
    return r;
}

__int128 jf_i128_mul(__int128 a, __int128 b) { return a * b; }

int64_t jf_l128_check(jf_l128 s)
{
    want(((uintptr_t)&s) % 16 == 0);
    want(offsetof(jf_l128, b) == 16 && sizeof(jf_l128) == 32);
    return s.a + (int64_t)(s.b >> 64) + (int64_t)(uint64_t)s.b;
}
jf_l128 jf_l128_make(int64_t a, int64_t hi, uint64_t lo)
{
    return (jf_l128){a, ((__int128)hi << 64) | lo};
}
int64_t jf_pad_sum(jf_pad p) { return p.a * 10000 + p.b * 100 + p.c; }

// The format says what follows: j int64_t, i int, d double, q __int128 (its two halves are
// added), p a pointer to an int64_t, s a jf_big (its fields are added).
int64_t jf_vsum(const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    int64_t s = 0;
    for (const char *f = format; *f; f++) {
        switch (*f) {
        case 'j': s += va_arg(ap, int64_t); break;
        case 'i': s += va_arg(ap, int); break;
        case 'd': s += (int64_t)va_arg(ap, double); break;
        case 'q': {
            __int128 q = va_arg(ap, __int128);
            s += (int64_t)(q >> 64) + (int64_t)(uint64_t)q;
            break;
        }
        case 'p': s += *va_arg(ap, int64_t *); break;
        case 's': {
            jf_big b = va_arg(ap, jf_big);
            s += b.a + b.b + b.c + (int64_t)b.d;
            break;
        }
        default: want(0);
        }
    }
    va_end(ap);
    return s;
}

int64_t jf_apply(int64_t (*f)(int64_t), int64_t x) { return f(x) + 1; }
double jf_apply_dd(double (*f)(double, double), double a, double b) { return f(a, b) * 2; }
jf_big jf_apply_big(jf_big (*f)(jf_big, int64_t), int64_t k)
{
    jf_big x = {1, 2, 3, 4.5};
    jf_big r = f(x, k);
    want(x.a == 1 && x.b == 2 && x.c == 3 && x.d == 4.5);
    return r;
}
__int128 jf_apply_i128(__int128 (*f)(__int128), __int128 x) { return f(x) + 1; }
int8_t jf_apply_narrow(int8_t (*f)(int8_t, uint16_t), int8_t a, uint16_t b)
{
    volatile int32_t wide = f(a, b);
    want(wide >= -128 && wide <= 127);
    return (int8_t)wide;
}
jf_l128 jf_apply_l128(jf_l128 (*f)(jf_l128), int64_t a)
{
    jf_l128 x = {a, ((__int128)a << 64) | 7};
    return f(x);
}
void jf_sort(int64_t *p, size_t n, int (*compare)(const void *, const void *))
{
    qsort(p, n, sizeof *p, compare);
}

// A frame with linear-stack locals and its own setjmp between the caller and a callback:
// a longjmp that is not its own passes through it, and its code after the call does not
// run when the callback throws.
static int64_t entered, left;
int64_t jf_apply_frame(int64_t (*f)(int64_t), int64_t x)
{
    volatile char pad[512];
    jmp_buf own;
    if (setjmp(own))
        return -1;
    for (size_t i = 0; i < sizeof pad; i++)
        pad[i] = (char)i;
    entered++;
    int64_t r = f(x);
    left++;
    want(pad[100] == 100 && pad[511] == (char)511);
    return r;
}
int64_t jf_frames_entered(void) { return entered; }
int64_t jf_frames_left(void) { return left; }

uintptr_t jf_stack_pointer(void)
{
    volatile char here;
    return (uintptr_t)&here;
}

// Lets the host's event loop run (the guest is suspended), then reads *p again.
extern void jl_wasm_yield_to_host(void);
int64_t jf_suspend(int64_t *p)
{
    int64_t before = *p;
    jl_wasm_yield_to_host();
    want(*p == before);
    return *p + 1;
}

int64_t jf_apply_loop(int64_t (*f)(int64_t), int64_t n)
{
    int64_t s = 0;
    for (int64_t i = 0; i < n; i++)
        s += f(i);
    return s;
}
