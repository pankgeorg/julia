// This file is a part of Julia. License is MIT: https://julialang.org/license

// When code compiled at run time is asked for (wasm-jit-tier.h): the entry counter and its
// threshold, first-call compilation of loops and of bodies the interpreter cannot run, the
// policies of --compile, failure memory, budgets, suppression during requests, redefinition,
// and the workloads that compare first and later calls under each policy.

#include "jitlayers.h"
#include "wasm-jit.h"
#include "wasm-jit-tier.h"
#include <inttypes.h>
#include <string>
#include <vector>
#include <algorithm>

using namespace jl_wasm_jit;

// The cost of entering the interpreter: a method that returns its argument, called through
// dispatch from C, timed over many calls.
static int tier_entry_cost(int argc, char **argv)
{
    long calls = argc > 1 ? atol(argv[1]) : 200000;
    jl_eval_string("cost_identity(x) = x");
    jl_value_t *f = jl_eval_string("cost_identity");
    jl_value_t *arg = jl_box_long(7);
    JL_GC_PUSH2(&f, &arg);
    double best = 1e300;
    for (int round = 0; round < 7; ++round) {
        uint64_t start = jl_hrtime();
        for (long i = 0; i < calls; ++i)
            jl_call1(f, arg);
        double ns = double(jl_hrtime() - start) / calls;
        printf("entry cost round %d: %.1f ns per call\n", round, ns);
        if (round > 0 && ns < best)
            best = ns;
    }
    JL_GC_POP();
    printf("entry cost: best %.1f ns per call over %ld calls (rounds 1-6)\n", best, calls);
    return 0;
}

// jl_static_show into a C string, so that it is ordered with printf's output.
static std::string shown(jl_value_t *v)
{
    ios_t s;
    ios_mem(&s, 0);
    jl_static_show((JL_STREAM *)&s, v);
    std::string text(s.buf, s.size);
    ios_close(&s);
    return text;
}

static void require(bool condition, const char *description)
{
    if (!condition) {
        fprintf(stderr, "tier fixture: %s\n", description);
        if (auto *ex = jl_exception_occurred())
            fprintf(stderr, "  %s\n", shown(ex).c_str());
        abort();
    }
}

static jl_value_t *ev(const std::string &source)
{
    jl_value_t *v = jl_eval_string(source.c_str());
    if (!v || jl_exception_occurred()) {
        fprintf(stderr, "tier fixture: evaluating:\n%s\n", source.c_str());
        require(false, "evaluation failed");
    }
    return v;
}

static intptr_t evi(const std::string &source)
{
    jl_value_t *v = ev(source);
    require(jl_typeis(v, jl_long_type), "expected an Int");
    return jl_unbox_long(v);
}

static void expect(const std::string &source, intptr_t expected)
{
    intptr_t got = evi(source);
    if (got != expected) {
        fprintf(stderr, "tier fixture: %s = %" PRIdPTR ", expected %" PRIdPTR "\n", source.c_str(), got, expected);
        require(false, "wrong result");
    }
}

static size_t world() { return jl_get_world_counter(); }
static const jl_wasm_tier_stats_t &stats = jl_wasm_tier_stats;
static auto &config = jl_wasm_tier_config;

// The CodeInstance dispatch runs for `f(args...)` in the current world: the MethodInstance
// its caches select, then that MethodInstance's first callable entry.
static jl_code_instance_t *dispatched(const std::string &call_tuple)
{
    jl_value_t *t = ev(call_tuple);
    JL_GC_PUSH1(&t);
    size_t n = jl_nfields(t);
    jl_value_t **args;
    JL_GC_PUSHARGS(args, n);
    for (size_t i = 0; i < n; ++i)
        args[i] = jl_get_nth_field(t, i);
    jl_method_instance_t *mi = jl_apply_lookup(args, n, world());
    jl_code_instance_t *ci = mi ? jl_method_compiled(mi, world()) : nullptr;
    JL_GC_POP();
    JL_GC_POP();
    return ci;
}

static bool interpreted(jl_code_instance_t *ci)
{
    return ci && jl_atomic_load_relaxed(&ci->invoke) == jl_fptr_interpret_call_addr;
}

static bool compiled(jl_code_instance_t *ci)
{
    return ci && lookup(ci, world()) != nullptr;
}

static jl_wasm_tier_counter_t counter(jl_code_instance_t *ci)
{
    return jl_wasm_tier_counter(reinterpret_cast<jl_value_t *>(ci));
}

static void print_stats(const char *when)
{
    const auto &s = stats;
    printf("stats %s: entries=%" PRIu64 " suppressed=%" PRIu64 " templates=%" PRIu64 " counters=%" PRIu64
           " requests=%" PRIu64 " promotions=%" PRIu64 " threshold=%" PRIu64 " loop=%" PRIu64 " required=%" PRIu64
           " force=%" PRIu64 " queued=%" PRIu64 " never=%" PRIu64 " retried=%" PRIu64 " refused_size=%" PRIu64
           " refused_budget=%" PRIu64 " deferred_stack=%" PRIu64 " promoted_calls=%" PRIu64 " reset=%" PRIu64
           " request_ms=%.1f max_request_ms=%.1f disabled=%d\n",
           when, s.entries, s.suppressed, s.templates, s.counters, s.requests, s.promotions,
           s.reasons[JL_WASM_TIER_THRESHOLD], s.reasons[JL_WASM_TIER_LOOP], s.reasons[JL_WASM_TIER_REQUIRED],
           s.reasons[JL_WASM_TIER_FORCE], s.reasons[JL_WASM_TIER_QUEUED], s.never, s.retried, s.refused_size,
           s.refused_budget, s.deferred_stack, s.promoted_calls, s.reset, s.request_ns / 1e6, s.max_request_ns / 1e6,
           s.disabled);
    printf("  statuses:");
    for (int i = 0; i < 32; ++i)
        if (s.statuses[i])
            printf(" %s=%" PRIu64, status_message(Status(i)), s.statuses[i]);
    printf("\n");
}

// Only Main's methods are counted: Core's and Base's stay in the interpreter (or the image)
// and are compiled only as callees inlined into Main's.
static void isolate(int option)
{
    jl_core_module->compile = JL_OPTIONS_COMPILE_MIN;
    jl_base_module->compile = JL_OPTIONS_COMPILE_MIN;
    jl_options.compile_enabled = option;
}

static int refuse;
extern "C" __attribute__((export_name("tier_refuse_install"))) int32_t tier_refuse_install()
{
    return refuse;
}

// Entry 30 promotes: 29 calls run in the interpreter, the 30th runs the code it compiled,
// and later calls, by any caller, run that code without entering the interpreter.
static void threshold()
{
    isolate(JL_OPTIONS_COMPILE_ON);
    require(config.threshold == 30, "the default threshold is not 30");
    ev("tf(x::Int) = x + 1");
    jl_code_instance_t *first = nullptr;
    for (int i = 1; i <= 29; ++i) {
        expect("tf(" + std::to_string(i) + ")", i + 1);
        jl_code_instance_t *ci = dispatched("(tf, 1)");
        require(interpreted(ci), "tf left the interpreter before entry 30");
        if (!first)
            first = ci;
        require(ci == first, "tf's interpreter entry changed");
        auto c = counter(ci);
        require(c.entries == uint32_t(i) && c.state == JL_WASM_TIER_COUNTING, "wrong count before the threshold");
    }
    require(stats.requests == 0, "a request before entry 30");
    printf("threshold: 29 entries interpreted, no request\n");
    expect("tf(30)", 31);
    auto c = counter(first);
    require(c.entries == 30 && c.state == JL_WASM_TIER_PROMOTED, "entry 30 did not promote");
    require(stats.requests == 1 && stats.promotions == 1 && stats.reasons[JL_WASM_TIER_THRESHOLD] == 1,
            "not one threshold request");
    require(stats.promoted_calls == 1, "entry 30 did not run the compiled code");
    jl_code_instance_t *code = dispatched("(tf, 1)");
    require(compiled(code) && code == c.compiled, "dispatch does not choose the compiled entry");
    printf("threshold: entry 30 promoted and ran compiled; dispatch chooses the compiled entry\n");
    for (int i = 31; i <= 100; ++i)
        expect("tf(" + std::to_string(i) + ")", i + 1);
    ev("tcaller(x::Int) = tf(x) * 2");
    ev("tmapped() = sum(map(tf, [1, 2, 3]))");
    expect("tcaller(5)", 12);
    expect("Base.invokelatest(tf, 5)", 6);
    expect("invoke(tf, Tuple{Int}, 5)", 6);
    for (int i = 0; i < 40; ++i)
        expect("tcaller(" + std::to_string(i) + ")", 2 * (i + 1));
    jl_code_instance_t *caller = dispatched("(tcaller, 1)");
    require(compiled(caller), "tcaller was not promoted");
    expect("tcaller(7)", 16);
    c = counter(first);
    require(c.entries == 30, "tf entered the interpreter after promotion");
    require(stats.requests == 2 && stats.promotions == 2, "tf was requested again");
    printf("threshold: tf's entry reused by top-level, interpreted, invokelatest, invoke and compiled callers; "
           "tf counted 30 entries, 2 requests in all\n");
    print_stats("threshold");
}

// Bodies with a backward branch compile on their first call; with eager_loops off they wait
// for the threshold like any other.
static void loop()
{
    isolate(JL_OPTIONS_COMPILE_ON);
    // Loops LLVM cannot replace with a closed form, whose 128-bit products are library calls.
    ev("tl(n::Int) = (s = 0; for i in 1:n; s ⊻= i; end; s)");
    ev("tw(n::Int) = (s = 0; i = 0; while i < n; i += 1; s ⊻= 3i; end; s)");
    expect("tl(100)", 100);
    jl_code_instance_t *code = dispatched("(tl, 1)");
    if (!compiled(code)) {
        print_stats("loop");
        printf("loop: tl %s, counted %u, state %u, last %s\n", interpreted(code) ? "interpreted" : "other",
               counter(code).entries, counter(code).state, status_message(Status(counter(code).last_status)));
    }
    require(compiled(code), "tl was not compiled on its first call");
    require(stats.reasons[JL_WASM_TIER_LOOP] == 1 && stats.promoted_calls == 1, "not a loop request on the first call");
    expect("tw(10)", 21);
    require(compiled(dispatched("(tw, 1)")), "tw was not compiled on its first call");
    config.eager_loops = 0;
    ev("tl2(n::Int) = (s = 0; for i in 1:n; s ⊻= i; end; s)");
    for (int i = 1; i <= 29; ++i)
        expect("tl2(4)", 4);
    require(interpreted(dispatched("(tl2, 1)")), "tl2 compiled before the threshold without eager loops");
    expect("tl2(4)", 4);
    require(compiled(dispatched("(tl2, 1)")), "tl2 not compiled at the threshold");
    config.eager_loops = 1;
    printf("loop: tl and tw compiled on their first call; without eager loops, at entry 30\n");
    print_stats("loop");
}

// A body the interpreter cannot run goes to the compiler on its first call; if the compiler
// cannot compile it either, the request is not made again.
static void llvmcall_path(int option)
{
    isolate(option);
    ev("import Core.Intrinsics: llvmcall");
    ev("tlc(x::Int32, y::Int32) = llvmcall(\"%3 = add i32 %1, %0\\nret i32 %3\", Int32, "
       "Tuple{Int32, Int32}, x, y)");
    ev("tlc_try(x) = try; Int(tlc(Int32(x), Int32(2))); catch e; e isa ErrorException ? -1 : -2; end");
    intptr_t first = evi("tlc_try(1)");
    uint64_t requests = stats.reasons[JL_WASM_TIER_REQUIRED];
    printf("llvmcall: first call gives %" PRIdPTR " after %" PRIu64 " request(s), statuses:", first, requests);
    for (int i = 0; i < 32; ++i)
        if (stats.statuses[i])
            printf(" %s=%" PRIu64, status_message(Status(i)), stats.statuses[i]);
    printf("\n");
    require(requests == 1, "the first call of an llvmcall body did not ask the compiler once");
    require(first == 3 || first == -1, "wrong llvmcall result");
    for (int i = 0; i < 100; ++i)
        require(evi("tlc_try(1)") == first, "llvmcall result changed");
    require(stats.reasons[JL_WASM_TIER_REQUIRED] == 1, "the llvmcall body was requested again");
    printf("llvmcall: 101 calls, 1 request (%s)\n", first == 3 ? "compiled" : "interpreter's error each call");
    print_stats("llvmcall");
}

// --compile=no: the compiler is never asked.
static void off()
{
    isolate(JL_OPTIONS_COMPILE_OFF);
    ev("tf(x::Int) = x + 1");
    ev("tl(n::Int) = (s = 0; for i in 1:n; s += i; end; s)");
    ev("import Core.Intrinsics: llvmcall");
    ev("tlc(x::Int32, y::Int32) = llvmcall(\"%3 = add i32 %1, %0\\nret i32 %3\", Int32, "
       "Tuple{Int32, Int32}, x, y)");
    for (int i = 0; i < 100; ++i) {
        expect("tf(" + std::to_string(i) + ")", i + 1);
        expect("tl(10)", 55);
    }
    ev("try; tlc(Int32(1), Int32(2)); catch; end");
    require(stats.requests == 0 && stats.entries == 0, "a request or a count under --compile=no");
    require(interpreted(dispatched("(tf, 1)")) && interpreted(dispatched("(tl, 1)")), "not interpreted");
    printf("off: 200 calls and an llvmcall body, 0 requests\n");
    print_stats("off");
}

// --compile=min: only the body the interpreter cannot run is asked for.
static void min_policy()
{
    isolate(JL_OPTIONS_COMPILE_MIN);
    ev("tf(x::Int) = x + 1");
    ev("tl(n::Int) = (s = 0; for i in 1:n; s += i; end; s)");
    for (int i = 0; i < 100; ++i) {
        expect("tf(" + std::to_string(i) + ")", i + 1);
        expect("tl(10)", 55);
    }
    require(stats.requests == 0, "a request for an interpretable body under --compile=min");
    printf("min: 200 calls of interpretable bodies, 0 requests\n");
    llvmcall_path(JL_OPTIONS_COMPILE_MIN);
}

// --compile=all: every method compiles on its first call.
static void force()
{
    isolate(JL_OPTIONS_COMPILE_ALL);
    ev("tf(x::Int) = x + 1");
    expect("tf(1)", 2);
    require(compiled(dispatched("(tf, 1)")), "tf was not compiled on its first call");
    require(stats.reasons[JL_WASM_TIER_FORCE] == 1 && stats.promoted_calls == 1, "not a force request on the first call");
    ev("tg(x::Int) = tf(x) + 1");
    expect("tg(1)", 3);
    require(compiled(dispatched("(tg, 1)")), "tg was not compiled on its first call");
    printf("force: tf and tg compiled on their first call\n");
    print_stats("force");
}

// A method whose requests fail stays interpreted and is asked for a bounded number of times:
// a transient failure (the host refuses the module) is retried after 60, 120 and 240 more
// entries, then never; a fresh method still compiles.
static void failing()
{
    isolate(JL_OPTIONS_COMPILE_ON);
    ev("tff(x::Int) = x * 3");
    refuse = 1;
    for (int i = 1; i <= 1000; ++i)
        expect("tff(" + std::to_string(i) + ")", 3 * i);
    jl_code_instance_t *ci = dispatched("(tff, 1)");
    auto c = counter(ci);
    printf("failing: 1000 calls, %" PRIu64 " requests, %" PRIu64 " retried, state %u, failures %u, last %s\n",
           stats.requests, stats.retried, c.state, c.failures, status_message(Status(c.last_status)));
    require(interpreted(ci), "tff left the interpreter");
    require(stats.requests == 1 + config.retries && stats.retried == config.retries, "requests not bounded by the retries");
    require(stats.statuses[int(Status::Instantiate)] == 1 + config.retries, "not the refusal's status");
    require(c.state == JL_WASM_TIER_NEVER, "tff is still counted for requests");
    refuse = 0;
    for (int i = 1; i <= 200; ++i)
        expect("tff(" + std::to_string(i) + ")", 3 * i);
    require(stats.requests == 1 + config.retries, "tff was asked for after giving up");
    ev("tfg(x::Int) = x * 4");
    for (int i = 1; i <= 30; ++i)
        expect("tfg(" + std::to_string(i) + ")", 4 * i);
    require(compiled(dispatched("(tfg, 1)")), "the compiler is not usable after the failures");
    printf("failing: no request after giving up; the next method compiles\n");
    print_stats("failing");
}

// Counters belong to the code counted: a redefined method is counted afresh, and so is a
// method whose compiled code a callee's redefinition invalidated. Older worlds keep their code.
static void redefine()
{
    isolate(JL_OPTIONS_COMPILE_ON);
    ev("tf(x::Int) = x + 1");
    for (int i = 1; i <= 30; ++i)
        expect("tf(" + std::to_string(i) + ")", i + 1);
    jl_code_instance_t *old = dispatched("(tf, 1)");
    require(compiled(old), "tf not promoted");
    size_t w_old = world();
    ev("tf(x::Int) = x + 2");
    jl_code_instance_t *fresh = nullptr;
    for (int i = 1; i <= 29; ++i) {
        expect("tf(" + std::to_string(i) + ")", i + 2);
        fresh = dispatched("(tf, 1)");
        require(interpreted(fresh) && counter(fresh).entries == uint32_t(i), "the redefinition is not counted afresh");
    }
    expect("tf(30)", 32);
    require(compiled(dispatched("(tf, 1)")) && counter(fresh).state == JL_WASM_TIER_PROMOTED,
            "the redefinition was not promoted at its entry 30");
    expect("Base.invoke_in_world(UInt(" + std::to_string(w_old) + "), tf, 1)", 2);
    printf("redefine: tf redefined, 29 interpreted entries, promoted at 30; the old world runs the old code\n");

    ev("rcallee(x::Int) = x + 10");
    ev("@noinline rcallee2(x::Int) = x + 100");
    ev("rcaller(x::Int) = rcallee(x) * 2 + rcallee2(x)");
    for (int i = 1; i <= 30; ++i)
        expect("rcaller(1)", 22 + 101);
    jl_code_instance_t *rc = dispatched("(rcaller, 1)");
    require(compiled(rc), "rcaller not promoted");
    uint64_t before = stats.requests;
    ev("rcallee(x::Int) = x + 20");
    expect("rcaller(1)", 42 + 101);
    jl_code_instance_t *again = dispatched("(rcaller, 1)");
    printf("redefine: after the callee's redefinition rcaller's entry is %s, %s, counted %u, state %u\n",
           again == rc ? "the old one" : "a new one", interpreted(again) ? "interpreted" : compiled(again) ? "compiled" : "other",
           again ? counter(again).entries : 0, again ? counter(again).state : 0);
    require(again != rc && interpreted(again) && counter(again).entries == 1,
            "rcaller's invalidated code is not counted afresh");
    for (int i = 2; i <= 30; ++i)
        expect("rcaller(1)", 42 + 101);
    require(compiled(dispatched("(rcaller, 1)")), "rcaller not promoted again");
    printf("redefine: a callee's redefinition invalidated rcaller; counted afresh and promoted again (%" PRIu64
           " requests)\n", stats.requests - before);

    // Repeated redefinition: each definition is promoted once.
    before = stats.requests;
    for (int k = 0; k < 10; ++k) {
        ev("tr(x::Int) = x + " + std::to_string(k));
        for (int i = 1; i <= 35; ++i)
            expect("tr(" + std::to_string(i) + ")", i + k);
        require(compiled(dispatched("(tr, 1)")), "a redefinition was not promoted");
    }
    require(stats.requests - before == 10, "not one request per definition");
    printf("redefine: 10 definitions of tr, 350 calls, 10 requests, every result right\n");
    print_stats("redefine");
}

// Exceptions through promoted code, caught by interpreted callers and by compiled ones.
static void exceptions()
{
    isolate(JL_OPTIONS_COMPILE_ON);
    ev("te(x::Int) = x > 0 ? x : throw(ArgumentError(\"negative\"))");
    ev("tcatch(x::Int) = try; te(x); catch e; e isa ArgumentError ? -1 : -2; end");
    for (int i = 1; i <= 30; ++i)
        expect("te(" + std::to_string(i) + ")", i);
    require(compiled(dispatched("(te, 1)")), "te not promoted");
    for (int i = 0; i < 40; ++i)
        expect("tcatch(" + std::to_string(i % 2 ? i : -i) + ")", i % 2 ? i : -1);
    require(compiled(dispatched("(tcatch, 1)")), "tcatch not promoted");
    expect("tcatch(-5)", -1);
    expect("try; te(-1); 0; catch e; e isa ArgumentError ? 1 : 2; end", 1);
    printf("exceptions: thrown from promoted te, caught by interpreted and promoted callers\n");
    print_stats("exceptions");
}

// Budgets: under yes, nothing is asked for while the cumulative budget is spent, or for a body
// over the statement limit; --compile=all is not budgeted.
static void budget()
{
    isolate(JL_OPTIONS_COMPILE_ON);
    config.budget_initial_ms = 0;
    config.budget_share = 0;
    ev("tb(x::Int) = x + 1");
    ev("tbl(n::Int) = (s = 0; for i in 1:n; s += i; end; s)");
    for (int i = 1; i <= 60; ++i)
        expect("tb(" + std::to_string(i) + ")", i + 1);
    expect("tbl(10)", 55);
    require(stats.requests == 0 && stats.refused_budget >= 32, "a request without budget");
    require(interpreted(dispatched("(tb, 1)")), "tb compiled without budget");
    config.budget_initial_ms = 10000;
    expect("tb(1)", 2);
    require(compiled(dispatched("(tb, 1)")) && stats.requests == 1, "no request once there was budget");
    printf("budget: %" PRIu64 " requests refused while spent, then tb compiled at its next entry\n", stats.refused_budget);
    config.max_statements = 5;
    ev("tbig(x::Int) = (a = x + 1; b = a * 2; c = b - 3; d = c * c; e = d + a; f = e * b; f - c)");
    for (int i = 1; i <= 40; ++i)
        evi("tbig(" + std::to_string(i) + ")");
    jl_code_instance_t *big = dispatched("(tbig, 1)");
    require(interpreted(big) && counter(big).state == JL_WASM_TIER_NEVER && stats.refused_size == 1,
            "a body over the statement limit was asked for");
    config.max_statements = 2000;
    printf("budget: a body over the statement limit stays interpreted, asked for 0 times\n");
    print_stats("budget");
}

// Inference runs the Compiler, interpreted unless the image compiled it: its entries are not
// counted, and no request is made from inside a request.
static void suppression()
{
    isolate(JL_OPTIONS_COMPILE_ON);
    ev("ts(x::Int) = x + 1");
    for (int i = 1; i <= 30; ++i)
        expect("ts(" + std::to_string(i) + ")", i + 1);
    jl_code_instance_t *code = dispatched("(ts, 1)");
    print_stats("suppression");
    printf("suppression: ts %s, counted %u, state %u, last %s\n", interpreted(code) ? "interpreted" : "compiled",
           counter(code).entries, counter(code).state, status_message(Status(counter(code).last_status)));
    require(compiled(code), "ts not promoted");
    // With an image whose Compiler is compiled, inference enters the interpreter rarely or never.
    require(stats.requests == 1, "entries during the request were requested");
    printf("suppression: %" PRIu64 " entries during requests not counted, %" PRIu64 " requests, %" PRIu64
           " queued\n", stats.suppressed, stats.requests, stats.reasons[JL_WASM_TIER_QUEUED]);
    require(stats.reasons[JL_WASM_TIER_QUEUED] == 0 || config.in_requests, "a queued request without in_requests");
    print_stats("suppression");
}

// Time to first result and later calls of each workload under the policy given.
static void workloads(const char *policy, bool isolated, const char *only)
{
    int option = strcmp(policy, "off") == 0 ? JL_OPTIONS_COMPILE_OFF
               : strcmp(policy, "min") == 0 ? JL_OPTIONS_COMPILE_MIN
               : strcmp(policy, "force") == 0 ? JL_OPTIONS_COMPILE_ALL : JL_OPTIONS_COMPILE_ON;
    if (isolated)
        isolate(option);
    else
        jl_options.compile_enabled = option;
    uint64_t t = jl_hrtime();
    ev("Base.include(Main, \"/tier/tier.jl\")");
    printf("workloads %s: loading tier.jl %.1f ms\n", policy, (jl_hrtime() - t) / 1e6);
    jl_value_t *list = ev("WORKLOADS");
    JL_GC_PUSH1(&list);
    size_t n = jl_array_nrows(reinterpret_cast<jl_array_t *>(list));
    const int runs = 12;
    for (size_t k = 0; k < n; ++k) {
        jl_value_t *pair = jl_array_ptr_ref(reinterpret_cast<jl_array_t *>(list), k);
        const char *name = jl_string_ptr(jl_get_nth_field(pair, 0));
        if (only && strcmp(only, name) != 0)
            continue;
        jl_value_t *fn = jl_get_nth_field(pair, 1);
        std::vector<double> ms;
        uint64_t requests = stats.requests, request_ns = stats.request_ns;
        jl_value_t *result = nullptr;
        for (int r = 0; r < runs; ++r) {
            uint64_t start = jl_hrtime();
            result = jl_call0(fn);
            ms.push_back((jl_hrtime() - start) / 1e6);
            require(result && !jl_exception_occurred(), "workload failed");
        }
        std::vector<double> tail(ms.end() - 5, ms.end());
        std::sort(tail.begin(), tail.end());
        printf("workload %s policy=%s first_ms=%.3f second_ms=%.3f third_ms=%.3f steady_ms=%.3f requests=%" PRIu64
               " request_ms=%.1f result=", name, policy, ms[0], ms[1], ms[2], tail[2], stats.requests - requests,
               (stats.request_ns - request_ns) / 1e6);
        printf("%s\n  runs_ms:", shown(result).c_str());
        for (double v : ms)
            printf(" %.3f", v);
        printf("\n");
    }
    JL_GC_POP();
    print_stats("workloads");
}

extern "C" int check_jit_tier(int argc, char **argv)
{
    require(jl_typeinf_func != nullptr, "inference was not initialized");
    const char *mode = argc > 0 ? argv[0] : "threshold";
    printf("mode %s, world %zu, threshold %u\n", mode, world(), config.threshold);
    if (strcmp(mode, "cost") == 0)
        return tier_entry_cost(argc, argv);
    if (strcmp(mode, "threshold") == 0)
        threshold();
    else if (strcmp(mode, "loop") == 0)
        loop();
    else if (strcmp(mode, "llvmcall") == 0)
        llvmcall_path(JL_OPTIONS_COMPILE_ON);
    else if (strcmp(mode, "off") == 0)
        off();
    else if (strcmp(mode, "min") == 0)
        min_policy();
    else if (strcmp(mode, "force") == 0)
        force();
    else if (strcmp(mode, "failing") == 0)
        failing();
    else if (strcmp(mode, "redefine") == 0)
        redefine();
    else if (strcmp(mode, "exceptions") == 0)
        exceptions();
    else if (strcmp(mode, "budget") == 0)
        budget();
    else if (strcmp(mode, "suppression") == 0)
        suppression();
    else if (strcmp(mode, "workloads") == 0)
    {
        bool isolated = argc > 2 && strcmp(argv[2], "isolated") == 0;
        const char *only = argc > 2 + isolated ? argv[2 + isolated] : nullptr;
        workloads(argc > 1 ? argv[1] : "auto", isolated, only);
    }
    else if (strcmp(mode, "boot") == 0)
        expect("1 + 1", 2);
    else if (strcmp(mode, "probe") == 0) {
        for (int i = 1; i < argc; ++i)
            printf("probe %s => %s\n", argv[i], shown(ev(argv[i])).c_str());
    }
    else
        require(false, "unknown mode");
    printf("guest-jit-tier %s: ok\n", mode);
    return 0;
}
