// This file is a part of Julia. License is MIT: https://julialang.org/license

// Code compiled at run time under Julia's dispatch: publication into CodeInstances,
// calls between run-time, image and interpreted code, world ages, invalidation, roots,
// and the engine limits and frame sizing image code has.

#include "jitlayers.h"
#include "wasm-jit.h"
#include "wasm-limits.h"
#include <inttypes.h>
#include <string>

using namespace jl_wasm_jit;

extern "C" JL_DLLEXPORT jl_method_instance_t *jl_get_unspecialized(jl_method_t *def);

static void require(bool condition, const char *description)
{
    if (!condition) {
        fprintf(stderr, "worlds fixture: %s\n", description);
        if (auto *ex = jl_exception_occurred()) {
            jl_static_show(JL_STDERR, ex);
            fputc('\n', stderr);
        }
        abort();
    }
}

static jl_value_t *ev(const char *source)
{
    jl_value_t *v = jl_eval_string(source);
    if (!v || jl_exception_occurred()) {
        fprintf(stderr, "worlds fixture: evaluating:\n%s\n", source);
        require(false, "evaluation failed");
    }
    return v;
}

static intptr_t evi(const char *source)
{
    jl_value_t *v = ev(source);
    require(jl_typeis(v, jl_long_type), "expected an Int");
    return jl_unbox_long(v);
}

static bool evb(const char *source)
{
    jl_value_t *v = ev(source);
    require(jl_is_bool(v), "expected a Bool");
    return v == jl_true;
}

static void expect(const char *source, intptr_t expected)
{
    intptr_t got = evi(source);
    printf("  %s = %" PRIdPTR "\n", source, (intptr_t)got);
    if (got != expected) {
        fprintf(stderr, "worlds fixture: %s = %" PRIdPTR ", expected %" PRIdPTR "\n", source, got, expected);
        require(false, "wrong result");
    }
}

static void expect_true(const char *source)
{
    printf("  %s\n", source);
    require(evb(source), source);
}

static size_t world() { return jl_get_world_counter(); }

static jl_method_instance_t *specialization(const char *signature)
{
    jl_value_t *sig = ev(signature);
    JL_GC_PUSH1(&sig);
    jl_value_t *mi = jl_get_specialization1(reinterpret_cast<jl_tupletype_t *>(sig), world());
    JL_GC_POP();
    require(mi && jl_is_method_instance(mi), "no method specialization");
    return reinterpret_cast<jl_method_instance_t *>(mi);
}

struct Compiled {
    Entry entry;
    CompileStats stats;
    size_t world;
};

static Compiled compile(const char *name, const char *signature, Status expected = Status::Ok)
{
    Compiled c{};
    c.world = world();
    jl_method_instance_t *mi = specialization(signature);
    JL_GC_PUSH1(&mi);
    Status status = jl_wasm_compile_method(mi, c.world, &c.entry, &c.stats);
    JL_GC_POP();
    const auto &s = c.stats;
    printf("compile %s world=%zu status=\"%s\" slot=%" PRIuPTR " inference_ms=%.3f ir_ms=%.3f passes_ms=%.3f"
           " emission_ms=%.3f first_emission_ms=%.3f rounds=%u step=%" PRIu64 " step_out=%" PRIu64
           " max_values=%" PRIu64 " max_locals=%" PRIu64 " prepare_ms=%.3f host_compile_ms=%.3f"
           " instantiate_ms=%.3f object=%zu module=%zu direct=%u image=%u trampolines=%u\n",
           name, c.world, status_message(status), c.entry.specptr, s.inference_ns / 1e6, s.ir_ns / 1e6,
           s.passes_ns / 1e6, s.emission_ns / 1e6, s.first_emission_ns / 1e6, s.emission_rounds,
           s.engine_step, s.engine_step_out, s.max_values, s.max_locals, s.link.prepare_ns / 1e6,
           s.link.host_compile_ns / 1e6, s.link.host_instantiate_ns / 1e6, s.link.object_bytes,
           s.link.module_bytes, s.direct_calls, s.image_calls, s.trampolines);
    if (status != expected)
        fprintf(stderr, "worlds fixture: %s: %s (symbol %s)\n", name, status_message(status), s.link.symbol);
    require(status == expected, "compilation status");
    return c;
}

// A published entry: the CodeInstance's invoke and specptr are the installed slots, with
// the flags of a specialized entry and not the image's.
static void check_published(const char *name, const Compiled &c)
{
    jl_code_instance_t *ci = c.entry.ci;
    require(ci != nullptr, "no CodeInstance");
    uint8_t flags = jl_atomic_load_relaxed(&ci->flags);
    uintptr_t invoke = reinterpret_cast<uintptr_t>(jl_atomic_load_relaxed(&ci->invoke));
    uintptr_t spec = reinterpret_cast<uintptr_t>(jl_atomic_load_relaxed(&ci->specptr.fptr));
    printf("  published %s: invoke=%" PRIuPTR " specptr=%" PRIuPTR " flags=0x%x min_world=%zu max_world=%zd\n",
           name, invoke, spec, flags, jl_atomic_load_relaxed(&ci->min_world),
           (ssize_t)jl_atomic_load_relaxed(&ci->max_world));
    require(c.entry.api == JL_INVOKE_SPECSIG, "not a specialized entry");
    require(invoke == c.entry.invoke && spec == c.entry.specptr, "CodeInstance entry is not the installed slots");
    require((flags & (JL_CI_FLAGS_SPECPTR_SPECIALIZED | JL_CI_FLAGS_INVOKE_MATCHES_SPECPTR)) ==
            (JL_CI_FLAGS_SPECPTR_SPECIALIZED | JL_CI_FLAGS_INVOKE_MATCHES_SPECPTR), "missing entry flags");
    require(!(flags & JL_CI_FLAGS_FROM_IMAGE), "run-time code flagged as image code");
    require(lookup(ci, c.world) && lookup(ci, c.world)->specptr == spec, "installed entry not found");
}

// The CodeInstance that jl_apply_generic runs for the call `f(args...)` in `w`: the
// MethodInstance its caches select, then that MethodInstance's first callable entry.
static jl_code_instance_t *dispatched(const char *call_tuple, size_t w)
{
    jl_value_t *t = ev(call_tuple);
    JL_GC_PUSH1(&t);
    size_t n = jl_nfields(t);
    jl_value_t **args;
    JL_GC_PUSHARGS(args, n);
    for (size_t i = 0; i < n; ++i)
        args[i] = jl_get_nth_field(t, i);
    jl_method_instance_t *mi = jl_apply_lookup(args, n, w);
    jl_code_instance_t *ci = mi ? jl_method_compiled(mi, w) : nullptr;
    JL_GC_POP();
    JL_GC_POP();
    return ci;
}

static void expect_dispatch(const char *call_tuple, size_t w, const Compiled &c)
{
    jl_code_instance_t *ci = dispatched(call_tuple, w);
    printf("  dispatch %s in world %zu -> %s\n", call_tuple, w, ci == c.entry.ci ? "run-time compiled entry" : "other");
    require(ci == c.entry.ci, "dispatch does not choose the compiled entry");
}

static void expect_not_dispatch(const char *call_tuple, size_t w, const Compiled &c)
{
    jl_code_instance_t *ci = dispatched(call_tuple, w);
    printf("  dispatch %s in world %zu -> %s\n", call_tuple, w, ci == c.entry.ci ? "stale entry" : "another entry");
    require(ci != c.entry.ci, "dispatch chose an entry outside its worlds");
}

extern "C" JL_DLLEXPORT const char *jl_wasm_allocation_failure_fatal;

static jl_code_instance_t *pending_ci;
static const char *redefine_during_install;
static jl_code_instance_t *cap_during_install;
static size_t cap_world;
static bool fill_during_install;
static int install_hooks;

static void **fill_libc()
{
    void **first = nullptr;
    for (size_t size = 64 * 1024 * 1024; size >= sizeof(void *);) {
        void **block = static_cast<void **>(malloc(size));
        if (block == nullptr) {
            size /= 2;
            continue;
        }
        *block = first;
        first = block;
    }
    return first;
}

static void free_libc(void **first)
{
    while (first != nullptr) {
        void **next = static_cast<void **>(*first);
        free(first);
        first = next;
    }
}

// The memory ceiling: libc's heap filled up to the module's maximum, then every free cell of
// the small pool classes (single-object svecs of 16 to 520 bytes, so no failed
// allocation leaves a partial object behind) taken, pass after pass until one takes
// nothing. What is taken is chained from Main.CEILING_HOLD; the libc blocks are returned.
static void **fill_memory()
{
    jl_gc_collect(JL_GC_FULL);
    void **first = fill_libc();
    jl_array_t *hold = reinterpret_cast<jl_array_t *>(jl_get_global(jl_main_module, jl_symbol("CEILING_HOLD")));
    size_t taken = 0, passes = 0;
    for (size_t pass_taken = 1; pass_taken > 0; ++passes) {
        pass_taken = 0;
        for (size_t n = 1; n <= 64; ++n) {
            for (bool full = false; !full;) {
                JL_TRY {
                    jl_svec_t *v = jl_alloc_svec(n);
                    jl_svecset(v, 0, jl_array_ptr_ref(hold, 0));
                    jl_array_ptr_set(hold, 0, reinterpret_cast<jl_value_t *>(v));
                    ++pass_taken;
                }
                JL_CATCH {
                    if (jl_current_exception(jl_current_task) != jl_memory_exception)
                        return nullptr;
                    full = true;
                }
            }
        }
        taken += pass_taken;
    }
    printf("  memory ceiling reached: %zu pool objects taken in %zu passes\n", taken, passes);
    return first;
}

static void **ceiling_libc;

// The host calls this while it installs each module, before the engine instantiates it.
extern "C" __attribute__((export_name("worlds_install_hook"))) int32_t worlds_install_hook()
{
    ++install_hooks;
    if (pending_ci && (jl_atomic_load_relaxed(&pending_ci->invoke) != nullptr ||
                       jl_atomic_load_relaxed(&pending_ci->specptr.fptr) != nullptr))
        return 1;
    if (cap_during_install) {
        jl_atomic_store_release(&cap_during_install->max_world, cap_world);
        cap_during_install = nullptr;
    }
    if (fill_during_install) {
        // The memory is already at its maximum: growing it here would detach the views
        // the host holds of the request and the reply.
        size_t pages = __builtin_wasm_memory_size(0);
        fill_during_install = false;
        // Filling runs out of Julia memory on purpose, which the compiler's own steps may not
        // (wasm-jit.cpp): it is done outside them.
        const char *work = jl_wasm_allocation_failure_fatal;
        jl_wasm_allocation_failure_fatal = nullptr;
        ceiling_libc = fill_memory();
        jl_wasm_allocation_failure_fatal = work;
        if (ceiling_libc == nullptr)
            return 3;
        if (__builtin_wasm_memory_size(0) != pages)
            return 4;
    }
    if (redefine_during_install) {
        const char *source = redefine_during_install;
        redefine_during_install = nullptr;
        if (!jl_eval_string(source) || jl_exception_occurred())
            return 2;
    }
    return 0;
}

static Compiled compile_watched(const char *name, const char *signature, Status expected = Status::Ok)
{
    jl_method_instance_t *mi = specialization(signature);
    pending_ci = reinterpret_cast<jl_code_instance_t *>(jl_rettype_inferred_native(mi, world(), world()));
    if (!jl_is_code_instance(pending_ci))
        pending_ci = nullptr;
    int hooks = install_hooks;
    Compiled c = compile(name, signature, expected);
    require(install_hooks > hooks, "the host did not report the installation");
    pending_ci = nullptr;
    return c;
}

static void define(const char *source)
{
    ev(source);
}


// What the CodeInstances reachable from the method table hold: the image entries run-time
// code can bind to directly.
static size_t census[6];

static int list_image_mi(jl_method_instance_t *mi, void *)
{
    for (auto *ci = jl_atomic_load_relaxed(&mi->cache); ci; ci = jl_atomic_load_relaxed(&ci->next)) {
        uint8_t flags = jl_atomic_load_relaxed(&ci->flags);
        jl_callptr_t invoke = jl_atomic_load_relaxed(&ci->invoke);
        void *spec = jl_atomic_load_relaxed(&ci->specptr.fptr);
        ++census[0];
        census[1] += invoke != nullptr;
        census[2] += spec != nullptr;
        census[3] += (flags & JL_CI_FLAGS_FROM_IMAGE) != 0;
        census[4] += invoke == jl_fptr_const_return_addr;
        census[5] += invoke == jl_fptr_args_addr;
    }
    return 1;
}

static int list_image_method(jl_typemap_entry_t *entry, void *env)
{
    jl_method_t *m = entry->func.method;
    jl_value_t *specs = jl_atomic_load_relaxed(&m->specializations);
    if (jl_is_svec(specs)) {
        for (size_t i = 0; i < jl_svec_len(specs); ++i) {
            jl_value_t *mi = jl_svecref(specs, i);
            if (mi && mi != jl_nothing)
                list_image_mi((jl_method_instance_t *)mi, env);
        }
    }
    else if (specs && jl_is_method_instance(specs)) {
        list_image_mi((jl_method_instance_t *)specs, env);
    }
    return 1;
}

static void list_image()
{
    jl_typemap_visitor(jl_atomic_load_relaxed(&jl_method_table->defs), list_image_method, nullptr);
    printf("census: %zu code instances, %zu with invoke, %zu with specptr, %zu from the image, %zu constant, %zu args\n",
           census[0], census[1], census[2], census[3], census[4], census[5]);
}

// The limit jl_set_stack_limit gives the running task for the current engine reserve.
static char *expected_stack_limit()
{
    jl_task_t *ct = jl_current_task;
    char *lo = static_cast<char *>(ct->ctx.stkbuf);
    require(lo != nullptr, "the running task has no linear stack bounds");
    size_t size = ct->ctx.bufsz;
    if (size > JL_STACK_LIMIT_RESERVE + jl_wasm_stack_span)
        return lo + size - jl_wasm_stack_span;
    return lo + JL_STACK_LIMIT_RESERVE;
}

// `first`: deep is the first code installed, so its engine step raises the reserve.
static void stack_overflow(bool first)
{
    define("deep(n::Int) = n == 0 ? 0 : deep(n - 1) + 1");
    jl_ptls_t ptls = jl_current_task->ptls;
    size_t span = jl_wasm_stack_span;
    char *limit = ptls->stack_limit;
    require(limit == expected_stack_limit() && jl_wasm_stack_limit == limit, "the running task's limit is not its own");
    Compiled deep = compile("deep", "Tuple{typeof(deep), Int}");
    check_published("deep", deep);
    printf("  stack span %zu -> %zu, running task's limit %+td (expected %+td)\n", span, jl_wasm_stack_span,
           ptls->stack_limit - limit, expected_stack_limit() - limit);
    if (first)
        require(jl_wasm_stack_span < span, "installing deep did not raise the engine reserve");
    require(ptls->stack_limit == expected_stack_limit() && jl_wasm_stack_limit == ptls->stack_limit,
            "the running task kept the limit of the smaller engine reserve");
    expect_dispatch("(deep, 10)", world(), deep);
    for (int i = 0; i < 3; ++i) {
        expect_true("try; deep(typemax(Int)); false; catch e; e isa StackOverflowError; end");
        expect("deep(1000)", 1000);
    }
    printf("stack overflow in run-time compiled code: caught and recovered\n");
}

static void many_locals(const char *count)
{
    int n = atoi(count);
    // Three variables keep inference linear in the length; every value still has two uses.
    std::string source = "function many_locals(x::Int)\n    a = x\n    b = x + 1\n";
    for (int i = 2; i <= n; ++i)
        source += "    t = xor(b * 3, a); a = b; b = t\n";
    source += "    return b\nend";
    uint64_t start = jl_hrtime();
    define(source.c_str());
    printf("many_locals defined in %.3f ms\n", (jl_hrtime() - start) / 1e6);
    start = jl_hrtime();
    intptr_t interpreted = evi("many_locals(5)");
    printf("many_locals interpreted in %.3f ms\n", (jl_hrtime() - start) / 1e6);
    Compiled c = compile("many_locals", "Tuple{typeof(many_locals), Int}");
    check_published("many_locals", c);
    require(c.stats.max_values > 25000, "the fixture does not exceed half the locals limit");
    require(c.stats.demoted_loads > 0 && c.stats.max_locals < JL_WASM_MAX_FUNCTION_LOCALS,
            "the locals bound did not apply");
    expect_dispatch("(many_locals, 5)", world(), c);
    expect("many_locals(5)", interpreted);
    printf("many locals: %" PRIu64 " values, %" PRIu64 " demoted loads, %" PRIu64 " locals emitted\n",
           c.stats.max_values, c.stats.demoted_loads, c.stats.max_locals);
}

static void compile_all()
{
    define("@noinline all_leaf(x::Int) = x * 3 + 1\nall_caller(x::Int) = all_leaf(x) + 1");
    // Dispatch reaches the compiler only where compilation is enabled; Core and Base, and
    // with them the interpreted Compiler, stay interpreted without being inferred first.
    jl_core_module->compile = JL_OPTIONS_COMPILE_MIN;
    jl_base_module->compile = JL_OPTIONS_COMPILE_MIN;
    jl_options.compile_enabled = JL_OPTIONS_COMPILE_ON;
    expect("all_caller(13)", 41);
    jl_options.compile_enabled = JL_OPTIONS_COMPILE_MIN;
    jl_code_instance_t *leaf = dispatched("(all_leaf, 13)", world());
    jl_code_instance_t *caller = dispatched("(all_caller, 13)", world());
    require(leaf && caller && lookup(leaf, world()) && lookup(caller, world()),
            "a first call did not compile its method");
    printf("compile on first call: all_leaf and all_caller dispatch to run-time compiled entries\n");
}

// Out of memory after the entry is published: the request raises OutOfMemoryError and
// leaves the compiler free for the next one.
static void out_of_memory()
{
    define("@noinline oom_target(x::Int) = x * 7\noom_after(x::Int) = x * 9\nconst CEILING_HOLD = Any[nothing]");
    // A method whose template exists, as after jl_compile_method_internal's fallback:
    // publication ends the dispatch entries that send the signature to it, which allocates.
    jl_method_instance_t *mi = specialization("Tuple{typeof(oom_target), Int}");
    require(jl_is_method_instance(jl_get_unspecialized(mi->def.method)), "oom_target has no template");
    Entry entry{};
    CompileStats stats{};
    free_libc(fill_libc());
    fill_during_install = true;
    bool raised = false;
    JL_GC_PUSH1(&mi);
    Status status = Status::Ok;
    JL_TRY {
        status = jl_wasm_compile_method(mi, world(), &entry, &stats);
    }
    JL_CATCH {
        raised = jl_current_exception(jl_current_task) == jl_memory_exception;
    }
    JL_GC_POP();
    require(!fill_during_install, "the install hook did not run");
    jl_array_ptr_set(reinterpret_cast<jl_array_t *>(jl_get_global(jl_main_module, jl_symbol("CEILING_HOLD"))), 0,
                     jl_nothing);
    free_libc(ceiling_libc);
    ceiling_libc = nullptr;
    jl_gc_collect(JL_GC_FULL);
    printf("  out of memory in publication: %s\n", raised ? "OutOfMemoryError raised" : status_message(status));
    require(raised, "the allocation after publication did not fail");
    jl_code_instance_t *ci = dispatched("(oom_target, 6)", world());
    require(ci && lookup(ci, world()), "the entry published before the error is not installed");
    expect("oom_target(6)", 42);
    Compiled after = compile("oom_after", "Tuple{typeof(oom_after), Int}");
    check_published("oom_after", after);
    expect("oom_after(6)", 54);
    printf("out of memory after publication: raised, and the next request compiled\n");
}

static double per_call_us(const char *call, intptr_t iterations, intptr_t expected)
{
    std::string source = std::string("let r = 0, t = ccall(:jl_hrtime, UInt64, ()); for i in 1:") + std::to_string(iterations) +
        "; r = " + call + "; end; (r == " + std::to_string(expected) + ") ? Int(ccall(:jl_hrtime, UInt64, ()) - t) : -1; end";
    intptr_t ns = evi(source.c_str());
    require(ns >= 0, "timing call returned a wrong result");
    return ns / 1e3 / iterations;
}

static void timings()
{
    define(
        "fibr(n::Int) = n < 2 ? n : fibr(n - 1) + fibr(n - 2)\n"
        "vecloop(n::Int) = (v = Int[]; for i in 1:n; push!(v, i * i); end; s = 0; for x in v; s += x; end; s)\n"
        "@noinline rt_leaf(x::Int) = x * 3 + 1\n"
        "leafloop(n::Int) = (s = 0; for i in 1:n; s += rt_leaf(i); end; s)\n");
    intptr_t fib = evi("fibr(15)");
    double interpreted = per_call_us("fibr(15)", 3, fib);
    uint64_t start = jl_hrtime();
    compile("fibr", "Tuple{typeof(fibr), Int}");
    double compile_ms = (jl_hrtime() - start) / 1e6;
    start = jl_hrtime();
    expect("fibr(15)", fib);
    double first = (jl_hrtime() - start) / 1e3;
    double steady = per_call_us("fibr(15)", 200, fib);
    printf("timing fibr(15) (1973 calls): interpreted %.1f us, compile %.3f ms, first compiled call %.1f us "
           "(from top level), steady compiled %.2f us\n", interpreted, compile_ms, first, steady);

    intptr_t v = evi("vecloop(1000)");
    double vi = per_call_us("vecloop(1000)", 3, v);
    Compiled vc = compile("vecloop", "Tuple{typeof(vecloop), Int}");
    double vr = per_call_us("vecloop(1000)", 200, v);
    printf("timing vecloop(1000) (push! into Vector{Int}, image code): interpreted %.1f us, run-time compiled %.2f us"
           " (image calls %u, trampolines %u)\n", vi, vr, vc.stats.image_calls, vc.stats.trampolines);

    intptr_t l = evi("leafloop(1000)");
    double li = per_call_us("leafloop(1000)", 3, l);
    Compiled lt = compile("leafloop", "Tuple{typeof(leafloop), Int}");
    double lj = per_call_us("leafloop(1000)", 50, l);
    compile("rt_leaf", "Tuple{typeof(rt_leaf), Int}");
    double lj2 = per_call_us("leafloop(1000)", 50, l);
    define("@noinline rt_leaf2(x::Int) = x * 3 + 1\nleafloop2(n::Int) = (s = 0; for i in 1:n; s += rt_leaf2(i); end; s)");
    compile("rt_leaf2", "Tuple{typeof(rt_leaf2), Int}");
    Compiled ld = compile("leafloop2", "Tuple{typeof(leafloop2), Int}");
    double ldirect = per_call_us("leafloop2(1000)", 200, l);
    printf("timing 1000 calls of a leaf: interpreted loop %.1f us; compiled loop through jl_invoke to the "
           "interpreted leaf %.1f us (trampolines %u), to the leaf compiled later %.1f us; compiled loop with "
           "direct calls %.2f us (direct calls %u)\n", li, lj, lt.stats.trampolines, lj2, ldirect, ld.stats.direct_calls);
}

static double per_call_us(const char *call, intptr_t iterations, intptr_t expected);

static bool published_entry_of(jl_code_instance_t *ci, Entry &entry)
{
    uint8_t flags;
    jl_callptr_t invoke;
    void *specptr;
    jl_read_codeinst_invoke(ci, &flags, &invoke, &specptr, 0);
    if (invoke == nullptr || invoke == jl_fptr_interpret_call_addr || specptr == nullptr)
        return false;
    entry.ci = ci;
    entry.specptr = reinterpret_cast<uintptr_t>(specptr);
    entry.api = jl_callptr_invoke_api(invoke);
    return true;
}

static void expect_in_world(const char *call, size_t w, intptr_t expected)
{
    std::string source = "Base.invoke_in_world(UInt(" + std::to_string(w) + "), " + call + ")";
    expect(source.c_str(), expected);
}

// Direct calls have no world check when they are made: a caller is published only while
// every callee it binds directly is valid in its compile world, and invalidation caps
// those callers with their callees.
static void bound_callees()
{
    define("@noinline bound_leaf(x::Int) = x + 1\n"
           "@noinline bound_callee(x::Int) = bound_leaf(x) * 2\n"
           "bound_caller(x::Int) = bound_callee(x) + 1");
    expect("bound_caller(40)", 83);
    Compiled callee = compile_watched("bound_callee", "Tuple{typeof(bound_callee), Int}");
    // The bound callee is invalidated while its caller is installed.
    redefine_during_install = "@noinline bound_leaf(x::Int) = x + 2";
    Compiled caller = compile_watched("bound_caller", "Tuple{typeof(bound_caller), Int}");
    require(redefine_during_install == nullptr, "the install hook did not run");
    require(caller.stats.direct_calls >= 1, "bound_caller does not call bound_callee directly");
    size_t callee_end = jl_atomic_load_relaxed(&callee.entry.ci->max_world);
    size_t caller_end = jl_atomic_load_relaxed(&caller.entry.ci->max_world);
    printf("  bound callee valid through %zd, its caller through %zd, compiled in world %zu, now %zu\n",
           (ssize_t)callee_end, (ssize_t)caller_end, caller.world, world());
    require(callee_end == caller.world && caller_end == caller.world, "the callee's invalidation did not cap its caller");
    check_published("bound_caller", caller);
    expect_not_dispatch("(bound_caller, 40)", world(), caller);
    expect_in_world("bound_caller, 40", caller.world, 83);
    expect("bound_caller(40)", 85);

    // The callee is invalidated after its caller is published.
    define("@noinline bound_leaf2(x::Int) = x + 1\n"
           "@noinline bound_callee2(x::Int) = bound_leaf2(x) * 2\n"
           "bound_caller3(x::Int) = bound_callee2(x) + 1");
    Compiled callee2 = compile_watched("bound_callee2", "Tuple{typeof(bound_callee2), Int}");
    Compiled caller3 = compile_watched("bound_caller3", "Tuple{typeof(bound_caller3), Int}");
    require(caller3.stats.direct_calls >= 1, "bound_caller3 does not call bound_callee2 directly");
    size_t w = world();
    define("@noinline bound_leaf2(x::Int) = x + 2");
    require(jl_atomic_load_relaxed(&callee2.entry.ci->max_world) == w &&
            jl_atomic_load_relaxed(&caller3.entry.ci->max_world) == w, "invalidation did not cap the direct caller");
    expect_not_dispatch("(bound_caller3, 40)", world(), caller3);
    expect_in_world("bound_caller3, 40", w, 83);
    expect("bound_caller3(40)", 85);

    // Bound callees outside the compile world. Invalidation caps a CodeInstance at the
    // world before the change, which a compilation started in is never after; the
    // fixture sets the caps itself. A callee capped while its caller is installed: the
    // caller is not published.
    define("@noinline forced_callee(x::Int) = x + 1\nforced_caller(x::Int) = forced_callee(x) + 1\n"
           "forced_caller2(x::Int) = forced_callee(x) + 2");
    Compiled forced = compile_watched("forced_callee", "Tuple{typeof(forced_callee), Int}");
    size_t forced_end = jl_atomic_load_relaxed(&forced.entry.ci->max_world);
    cap_during_install = forced.entry.ci;
    cap_world = world() - 1;
    Compiled rejected = compile_watched("forced_caller", "Tuple{typeof(forced_caller), Int}", Status::World);
    require(cap_during_install == nullptr, "the install hook did not run");
    require(rejected.entry.ci == nullptr, "a caller bound to a callee outside its world was published");
    jl_atomic_store_release(&forced.entry.ci->max_world, forced_end);
    // A caller whose inferred code names an installed callee already outside the compile
    // world binds it neither as installed nor as published code.
    jl_method_instance_t *mi = specialization("Tuple{typeof(forced_caller2), Int}");
    JL_GC_PUSH1(&mi);
    jl_code_instance_t *inferred = jl_type_infer(mi, world(), SOURCE_MODE_ABI, 0);
    JL_GC_POP();
    require(inferred && jl_atomic_load_relaxed(&inferred->inferred) != jl_nothing, "forced_caller2 was not inferred");
    jl_atomic_store_release(&forced.entry.ci->max_world, world() - 1);
    Compiled unbound = compile_watched("forced_caller2", "Tuple{typeof(forced_caller2), Int}");
    require(unbound.entry.ci == inferred, "forced_caller2 was inferred again");
    require(unbound.stats.direct_calls == 0 && unbound.stats.image_calls == 0 && unbound.stats.trampolines >= 1,
            "a callee outside the compile world was bound directly");
    expect("forced_caller2(40)", 43);
    jl_atomic_store_release(&forced.entry.ci->max_world, forced_end);
    printf("bound callees: capped with their callers, never bound outside the compile world\n");
}

// With an image that has compiled code (image.jl): run-time code binds the image's
// entries directly, and image code reaches run-time code through dispatch.
static void image_code()
{
    jl_code_instance_t *leaf = dispatched("(img_leaf, 7)", world());
    Entry image_entry;
    require(leaf && (jl_atomic_load_relaxed(&leaf->flags) & JL_CI_FLAGS_FROM_IMAGE) &&
            published_entry_of(leaf, image_entry) && image_entry.api == JL_INVOKE_SPECSIG,
            "img_leaf has no specialized image entry");
    define("rt_to_image(x::Int) = img_leaf(x) + 1");
    Compiled caller = compile_watched("rt_to_image", "Tuple{typeof(rt_to_image), Int}");
    check_published("rt_to_image", caller);
    require(caller.stats.image_calls >= 1 && caller.stats.trampolines == 0,
            "run-time code does not call the image's entry directly");
    expect("rt_to_image(7)", 38);

    jl_code_instance_t *loop = dispatched("(img_loop, 10)", world());
    require(loop && (jl_atomic_load_relaxed(&loop->flags) & JL_CI_FLAGS_FROM_IMAGE) &&
            jl_atomic_load_relaxed(&loop->invoke) != nullptr &&
            jl_atomic_load_relaxed(&loop->invoke) != jl_fptr_interpret_call_addr, "img_loop has no image code");
    jl_code_instance_t *before = dispatched("(rt_leaf, 1)", world());
    require(!before || !lookup(before, world()), "rt_leaf already has run-time code");
    intptr_t sum = evi("img_loop(1000)");
    double interpreted = per_call_us("img_loop(1000)", 3, sum);
    Compiled leafc = compile_watched("rt_leaf", "Tuple{typeof(rt_leaf), Int}");
    check_published("rt_leaf", leafc);
    expect_dispatch("(rt_leaf, 1)", world(), leafc);
    double compiled = per_call_us("img_loop(1000)", 50, sum);
    printf("image loop over 1000 calls of rt_leaf: interpreted leaf %.1f us, run-time compiled leaf %.1f us\n",
           interpreted, compiled);
    require(compiled * 4 < interpreted, "image code does not reach the run-time compiled leaf");
    printf("image code: run-time code binds it directly (image calls %u), and it calls run-time code\n",
           caller.stats.image_calls);
}

// Redefinitions while code is being installed. A caller whose callee is redefined is
// invalidated through its backedge: its entry is published for the worlds it was valid in
// and never chosen in later ones. A replaced method's own CodeInstance stays valid (only
// its callers and the dispatch caches are invalidated, gf.c jl_method_table_invalidate);
// dispatch in later worlds reaches the new method instead.
static void late_publication()
{
    define("@noinline late_callee(x::Int) = x + 1\nlate_caller(x::Int) = late_callee(x) + 1\nstale(x::Int) = x + 1");
    expect("late_caller(40)", 42);
    redefine_during_install = "@noinline late_callee(x::Int) = x + 2";
    Compiled late = compile_watched("late_caller", "Tuple{typeof(late_caller), Int}");
    require(redefine_during_install == nullptr, "the install hook did not run");
    size_t wl = jl_atomic_load_relaxed(&late.entry.ci->max_world);
    printf("  late caller: compiled in world %zu, valid through %zd, now world %zu\n", late.world, (ssize_t)wl, world());
    require(wl == late.world && wl < world(), "the late entry was not limited to its worlds");
    check_published("late_caller", late);
    expect_not_dispatch("(late_caller, 40)", world(), late);
    expect_dispatch("(late_caller, 40)", wl, late);
    expect("late_caller(40)", 43);
    std::string old = "Base.invoke_in_world(UInt(" + std::to_string(wl) + "), late_caller, 40)";
    expect(old.c_str(), 42);

    redefine_during_install = "stale(x::Int) = x + 2";
    Compiled stale = compile_watched("stale", "Tuple{typeof(stale), Int}");
    require(redefine_during_install == nullptr, "the install hook did not run");
    printf("  replaced method: compiled in world %zu, valid through %zd, now world %zu\n", stale.world,
           (ssize_t)jl_atomic_load_relaxed(&stale.entry.ci->max_world), world());
    check_published("stale", stale);
    expect_not_dispatch("(stale, 40)", world(), stale);
    expect("stale(40)", 42);
    old = "Base.invoke_in_world(UInt(" + std::to_string(stale.world) + "), stale, 40)";
    expect(old.c_str(), 41);
    expect_dispatch("(stale, 40)", stale.world, stale);
    bound_callees();
}

static void worlds()
{
    // World ages, invalidation and the routes into and out of run-time compiled code.
    define(
        "@noinline callee(x::Integer) = x + 1\n"
        "caller(x::Int) = callee(x) + 1\n"
        "caller2(x::Int) = callee(x) * 2\n"
        "const ROOT = ccall(:jl_get_current_task, Any, ())\n"
        "switchto(t) = (ccall(:jl_set_next_task, Cvoid, (Any,), t); ccall(:jl_switch, Cvoid, ()); nothing)\n"
        "const PAUSED_RESULT = Base.RefValue{Int}(0)\n"
        "paused_caller(x::Int) = (switchto(ROOT); r = callee(x); PAUSED_RESULT[] = r; switchto(ROOT); r)\n"
        "piped(x::Int) = x |> callee\n"
        "lit(x::Int) = x == 0 ? \"runtime literal\" : \"other literal\"\n"
        "@eval litref(x::Int) = x == 0 ? $(Base.RefValue{Int}(7)) : nothing\n"
        "const ADDER = (n -> (x::Int -> x + n[]))(Base.RefValue{Int}(1000))\n"
        "@noinline callee2(x::Integer) = x + 1\n"
        "@noinline redefine2() = (Core.eval(Main, :(callee2(x::Integer) = x + 2)); nothing)\n"
        "running_caller(x::Int) = (redefine2(); (callee2(x), Base.invokelatest(callee2, x)))\n"
        "");
    size_t w0 = world();
    printf("world %zu: methods defined\n", w0);

    // Caller first: its call to the uncompiled callee goes through jl_invoke.
    Compiled caller = compile_watched("caller", "Tuple{typeof(caller), Int}");
    check_published("caller", caller);
    require(caller.stats.trampolines >= 1, "the call to an uncompiled callee is not through jl_invoke");
    expect("caller(40)", 42);
    // The callee is now inferred; a call before it is compiled caches an interpreter entry
    // ahead of the inferred one, which publication must not leave in front.
    expect("callee(40)", 41);
    Compiled callee = compile_watched("callee", "Tuple{typeof(callee), Int}");
    check_published("callee", callee);
    expect_dispatch("(callee, 40)", world(), callee);
    expect("callee(40)", 41);
    expect("caller(40)", 42);
    Compiled caller2 = compile_watched("caller2", "Tuple{typeof(caller2), Int}");
    check_published("caller2", caller2);
    require(caller2.stats.direct_calls >= 1, "no direct call between run-time compiled code");
    expect("caller2(40)", 82);
    expect_dispatch("(caller2, 40)", world(), caller2);
    Compiled repeat = compile("caller2", "Tuple{typeof(caller2), Int}");
    require(repeat.entry.specptr == caller2.entry.specptr, "a repeated request installed new code");

    // Run-time code calling image methods. Image methods with published code are bound
    // directly; the others (all of them in an image without compiled code) are called
    // through jl_invoke and run whatever code they have.
    const char *image_body = "(v = Int[]; for i in 1:x; push!(v, i); end; length(v))";
    define(("@noinline img_caller(x::Int) = " + std::string(image_body)).c_str());
    Compiled img = compile_watched("img_caller", "Tuple{typeof(img_caller), Int}");
    check_published("img_caller", img);
    require(img.stats.image_calls + img.stats.trampolines >= 1, "run-time code does not call image methods");
    expect("img_caller(1234)", 1234);
    expect("40 |> callee", 41);
    expect("piped(40)", 41);
    expect("Base.invokelatest(callee, 40)", 41);
    expect("Core._apply_iterate(iterate, callee, (40,))", 41);
    expect("(v = map(callee, [1, 2, 3]); v[1] + v[2] + v[3])", 9);
    expect("invoke(callee, Tuple{Integer}, 40)", 41);

    // Literals, a closure's capture and live CodeInstances across full collections.
    Compiled lit = compile_watched("lit", "Tuple{typeof(lit), Int}");
    Compiled litref = compile_watched("litref", "Tuple{typeof(litref), Int}");
    Compiled adder = compile_watched("ADDER", "Tuple{typeof(ADDER), Int}");
    check_published("lit", lit);
    check_published("litref", litref);
    check_published("ADDER", adder);
    jl_value_t *lit_before = ev("lit(0)");
    jl_value_t *ref_before = ev("litref(0)");
    expect("ADDER(1)", 1001);

    // A task paused inside run-time compiled code of world w1: it runs in the world it was
    // created in, and switches back to the root task before and after its call.
    Compiled paused = compile_watched("paused_caller", "Tuple{typeof(paused_caller), Int}");
    check_published("paused_caller", paused);
    size_t w1 = world();
    define("const PT = ccall(:jl_new_task, Any, (Any, Any, Int), () -> paused_caller(40), nothing, 0); switchto(PT)");
    expect("PAUSED_RESULT[]", 0);

    // A more specific method: callers compiled before keep their code for older worlds.
    define("@noinline callee(x::Int) = x + 100");
    size_t w2 = world();
    printf("world %zu: more specific callee(::Int)\n", w2);
    require(jl_atomic_load_relaxed(&caller.entry.ci->max_world) < w2, "caller was not invalidated");
    require(jl_atomic_load_relaxed(&caller2.entry.ci->max_world) < w2, "caller2 was not invalidated");
    require(jl_atomic_load_relaxed(&caller.entry.ci->invoke) == reinterpret_cast<jl_callptr_t>(caller.entry.invoke),
            "an invalidated entry lost its code");
    expect_not_dispatch("(caller, 40)", w2, caller);
    expect_dispatch("(caller, 40)", w1, caller);
    expect("caller(40)", 141);
    expect("caller2(40)", 280);
    expect("Base.invokelatest(callee, 40)", 140);
    expect("invoke(callee, Tuple{Integer}, 40)", 41);
    std::string old = "Base.invoke_in_world(UInt(" + std::to_string(w1) + "), caller, 40)";
    expect(old.c_str(), 42);
    old = "Base.invoke_in_world(UInt(" + std::to_string(w1) + "), caller2, 40)";
    expect(old.c_str(), 82);
    Compiled caller_new = compile_watched("caller (world 2)", "Tuple{typeof(caller), Int}");
    check_published("caller (world 2)", caller_new);
    require(caller_new.entry.ci != caller.entry.ci && caller_new.entry.specptr != caller.entry.specptr,
            "the new world reused the invalidated entry");
    expect_dispatch("(caller, 40)", world(), caller_new);
    expect("caller(40)", 141);

    // Redefinition and deletion.
    define("@noinline callee(x::Int) = x + 200");
    size_t w3 = world();
    expect("caller(40)", 241);
    expect("callee(40)", 240);
    old = "Base.invoke_in_world(UInt(" + std::to_string(w1) + "), caller, 40)";
    expect(old.c_str(), 42);
    old = "Base.invoke_in_world(UInt(" + std::to_string(w2) + "), caller, 40)";
    expect(old.c_str(), 141);
    // Deleting a method that replaced another makes the replaced one callable again;
    // deleting that one leaves callee(::Integer), whose compiled entry dispatch chooses again.
    const char *delete_int = "Base.delete_method(ccall(:jl_gf_invoke_lookup, Any, (Any, Any, UInt), "
        "Tuple{typeof(callee), Int}, nothing, ccall(:jl_get_world_counter, UInt, ())))";
    define(delete_int);
    size_t w4 = world();
    expect("callee(40)", 140);
    expect("caller(40)", 141);
    define(delete_int);
    size_t w5 = world();
    printf("worlds %zu, %zu, %zu: callee(::Int) redefined, deleted, deleted again\n", w3, w4, w5);
    expect("callee(40)", 41);
    expect("caller(40)", 42);
    expect_dispatch("(callee, 40)", w5, callee);
    expect("Base.invokelatest(callee, 40)", 41);

    // Full collections while the paused task holds a frame of world w1.
    for (int i = 0; i < 3; ++i) {
        define("let a = Any[]; for i in 1:20000; push!(a, Base.RefValue{Int}(i)); end; end");
        jl_gc_collect(JL_GC_FULL);
    }
    require(ev("lit(0)") == lit_before && ev("litref(0)") == ref_before, "literals changed across collection");
    expect_true("lit(0) === \"runtime literal\" && litref(0)[] == 7");
    expect("ADDER(1)", 1001);
    expect("(switchto(PT); PAUSED_RESULT[])", 41);
    expect_dispatch("(paused_caller, 40)", w1, paused);
    old = "Base.invoke_in_world(UInt(" + std::to_string(w1) + "), caller, 40)";
    expect(old.c_str(), 42);

    // A caller running while its callee is redefined keeps its world's callee.
    Compiled callee2 = compile_watched("callee2", "Tuple{typeof(callee2), Int}");
    Compiled running = compile_watched("running_caller", "Tuple{typeof(running_caller), Int}");
    check_published("running_caller", running);
    require(running.stats.direct_calls >= 1, "running_caller does not call callee2 directly");
    expect_true("running_caller(40) == (41, 42)");
    expect_not_dispatch("(callee2, 40)", world(), callee2);
    expect("callee2(40)", 42);

    late_publication();
    printf("worlds: %d installation hooks, no entry visible before installation\n", install_hooks);
}

extern "C" int check_jit_eh(int argc, char **argv);

extern "C" int check_jit_worlds(int argc, char **argv)
{
    require(jl_typeinf_func != nullptr, "inference was not initialized");
    const char *mode = argc > 0 ? argv[0] : "worlds";
    printf("mode %s, world %zu\n", mode, world());
    if (strcmp(mode, "stack") == 0)
        stack_overflow(true);
    else if (strcmp(mode, "locals") == 0)
        many_locals(argc > 1 ? argv[1] : "12600");
    else if (strcmp(mode, "compile-all") == 0)
        compile_all();
    else if (strcmp(mode, "late") == 0)
        late_publication();
    else if (strcmp(mode, "oom") == 0)
        out_of_memory();
    else if (strcmp(mode, "image") == 0)
        image_code();
    else if (strcmp(mode, "census") == 0)
        list_image();
    else if (strcmp(mode, "timings") == 0)
        timings();
    else if (strncmp(mode, "eh", 2) == 0)
        return check_jit_eh(argc, argv);
    else {
        worlds();
        stack_overflow(false);
    }
    puts("guest-jit-worlds: ok");
    return 0;
}
