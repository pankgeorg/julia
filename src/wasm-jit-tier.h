#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_WASM_JIT_TIER_H
#define JL_WASM_JIT_TIER_H

#include "julia.h"

#ifdef __cplusplus
extern "C" {
#endif

// When the run-time compiler (wasm-jit.cpp) is asked for code, by the compile setting that
// applies to a method (--compile, or its module's own no or min, which --compile=no
// overrides):
//   no:  never;
//   min: only for a body the interpreter cannot run (llvmcall), and on an explicit request
//        for code (jl_compile_codeinst);
//   yes: at the interpreter threshold (eight times that for system image methods), or on
//        first entry for a force marker or a backward branch outside the system image.
//        Compiled templates count expensive calls per concrete signature at four times
//        the threshold.
//   all: on the first interpreter entry.
// During nonincremental image generation under --compile=min only dispatch can request
// a body the interpreter cannot run. Automatic tiering and explicit requests stay off
// during all output generation. Automatic tiering skips top-level code, opaque closures
// and interpreted templates (a template whose body the interpreter cannot run leads
// to a request for its specialization). The fields are read at
// each decision; the environment variables named set them when the first decision is made.
typedef struct {
    uint32_t threshold;          // JULIA_WASM_TIER_THRESHOLD (3); 0 acts as 1
    uint32_t eager_loops;        // JULIA_WASM_TIER_LOOPS (1): 0 none, 1 methods not in the image, 2 all
    uint32_t max_statements;     // JULIA_WASM_TIER_MAX_STATEMENTS (2000): under yes, a longer body stays interpreted
    uint32_t budget_initial_ms;  // JULIA_WASM_TIER_BUDGET_MS (10000) and
    uint32_t budget_share;       // JULIA_WASM_TIER_BUDGET_SHARE (50): under yes, requests stop while the time spent
                                 // in requests exceeds the first plus this percentage of the time since the first
                                 // decision, and resume when it no longer does
    uint32_t retries;            // JULIA_WASM_TIER_RETRIES (3, at most 16): requests after transient failures,
                                 // per method
    uint32_t min_stack;          // JULIA_WASM_TIER_MIN_STACK (32768): under yes, a request waits for this much
                                 // stack above the limit
    uint32_t max_counters;       // JULIA_WASM_TIER_MAX_COUNTERS (16384): code counted at once; when full, the
                                 // counters of code dispatch no longer chooses are dropped, then those that
                                 // only count, and code is not counted while it stays full
    uint32_t trace;              // JULIA_WASM_TIER_TRACE (0): one line per request on stderr
    uint32_t image_methods;      // JULIA_WASM_TIER_IMAGE (1): under yes, 0 leaves a method the image brought
                                 // with the code the image gave it (but for a body the interpreter cannot
                                 // run), 1 counts it as any other
} jl_wasm_tier_config_t;

enum {
    JL_WASM_TIER_THRESHOLD,     // entered `threshold` times
    JL_WASM_TIER_LOOP,          // first call of a body with a backward branch or a force-compile marker
    JL_WASM_TIER_REQUIRED,      // a body the interpreter cannot run, or an explicit request (precompile)
    JL_WASM_TIER_FORCE,         // first call under `all`
    JL_WASM_TIER_REASONS
};

typedef struct {
    uint64_t entries;           // interpreter and boxed entries considered
    uint64_t suppressed;        // interpreter entries during a request or inference, not counted
    uint64_t templates;         // interpreter entries not counted: of a method's unspecialized template, or
                                // under min of inferred code the interpreter can run
    uint64_t counters;          // counters made
    uint64_t live;              // counters held now
    uint64_t sweeps;            // times the table was full
    uint64_t swept;             // counters dropped from it
    uint64_t uncounted;         // first entries not counted: the table was full of counters worth keeping
    uint64_t requests;          // requests made
    uint64_t promotions;        // requests that left the method with code
    uint64_t reasons[JL_WASM_TIER_REASONS];
    uint64_t statuses[32];      // requests by result (jl_wasm_jit::Status)
    uint64_t never;             // code instances left to the interpreter after a permanent failure
    uint64_t retried;           // requests made after a transient failure
    uint64_t refused_size;      // requests not made: body over max_statements
    uint64_t refused_budget;    // requests not made: cumulative budget spent
    uint64_t deferred_stack;    // requests put off: less than min_stack left
    uint64_t promoted_calls;    // entries that ran promoted code instead of a fallback
    uint64_t reset;             // promoted entries counted again: their compiled code was invalidated
    uint64_t caught;            // exceptions raised by a request or its preparation, not raised by the hooks
    uint64_t request_ns;        // time in requests
    uint64_t max_request_ns;
    uint64_t image;             // interpreter entries not counted: of a method the image brought, under yes
    int32_t disabled;           // the result that stopped all requests in this process, or 0
} jl_wasm_tier_stats_t;

// A counter's state, as jl_wasm_tier_counter reports it; UNCOUNTED is a template's.
enum { JL_WASM_TIER_COUNTING, JL_WASM_TIER_PROMOTED, JL_WASM_TIER_NEVER, JL_WASM_TIER_UNCOUNTED, JL_WASM_TIER_ABSENT };

typedef struct {
    uint32_t entries;
    uint32_t state;
    uint32_t failures;
    uint32_t last_status;
    jl_code_instance_t *compiled;
} jl_wasm_tier_counter_t;

extern JL_DLLEXPORT jl_wasm_tier_config_t jl_wasm_tier_config;
extern JL_DLLEXPORT jl_wasm_tier_stats_t jl_wasm_tier_stats;
JL_DLLEXPORT jl_wasm_tier_counter_t jl_wasm_tier_counter(jl_value_t *code) JL_NOTSAFEPOINT;

// Method dispatch (gf.c) receives the call result, or NULL to run the template.
jl_value_t *jl_wasm_tier_boxed(jl_value_t *f, jl_value_t **args, uint32_t nargs,
                                jl_code_instance_t *ci, int sparam) JL_CANSAFEPOINT;

// Method dispatch (gf.c): the code to run for this call instead of
// interpreting `ci`, or NULL. Raises nothing, and keeps errno.
JL_DLLEXPORT jl_code_instance_t *jl_wasm_tier_entry(jl_value_t *f, jl_value_t **args, uint32_t nargs,
                                                    jl_code_instance_t *ci) JL_CANSAFEPOINT;
// Dispatch's first call of a method (gf.c): whether a method under `option` starts in the
// interpreter rather than being inferred and compiled.
JL_DLLEXPORT int jl_wasm_tier_interprets_first(int option) JL_NOTSAFEPOINT;
// Only dispatch can supply the MethodInstance whose body requires compilation.
// Explicit CodeInstance requests pass NULL.
int jl_wasm_tier_compile_codeinst(jl_code_instance_t *ci, jl_method_instance_t *required) JL_CANSAFEPOINT;

#ifdef __cplusplus
}
#endif

#endif

#endif
