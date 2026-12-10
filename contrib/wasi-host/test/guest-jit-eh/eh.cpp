// This file is a part of Julia. License is MIT: https://julialang.org/license

// Exceptions, unwinding and backtraces through code compiled at run time, mixed with image
// code and the interpreter, and requests that fail inside the compiler. Runs on the image
// built from guest-jit-worlds/image.jl, with eh.jl loaded from /eh and Base's stack traces
// from /base (the host preopens both).

#include "jitlayers.h"
#include "wasm-jit.h"
#include <inttypes.h>
#include <string>

using namespace jl_wasm_jit;

extern "C" void jl_wasm_interrupt(void);
extern "C" JL_DLLEXPORT uint64_t jl_wasm_host_yield_count(void) JL_NOTSAFEPOINT;
extern "C" JL_DLLEXPORT jl_value_t *jl_get_excstack(jl_task_t *task, int include_bt, int max_entries);
extern "C" JL_DLLEXPORT size_t jl_wasm_jit_failing_allocation;
extern "C" JL_DLLEXPORT uint32_t jl_wasm_interrupts_forced;
extern "C" JL_DLLEXPORT const size_t jl_wasm_compiler_stack_size;
extern "C" JL_DLLEXPORT void jl_wasm_on_compiler_stack(void (*fn)(void *), void *arg);
extern "C" char __stack_low[], __data_end[];

namespace {

void require(bool condition, const char *description)
{
    if (!condition) {
        fprintf(stderr, "eh fixture: %s\n", description);
        if (auto *ex = jl_exception_occurred()) {
            jl_static_show(JL_STDERR, ex);
            fputc('\n', stderr);
        }
        abort();
    }
}

jl_value_t *ev(const std::string &source)
{
    jl_value_t *v = jl_eval_string(source.c_str());
    if (!v || jl_exception_occurred()) {
        fprintf(stderr, "eh fixture: evaluating:\n%s\n", source.c_str());
        require(false, "evaluation failed");
    }
    return v;
}

// The running task's state where the fixture calls into Julia: its stack pointer, handler
// chain, frame chain and exception stack must be the same after every call.
struct State {
    uintptr_t sp;
    jl_handler_t *eh;
    jl_gcframe_t *gcstack;
    size_t excstack;
    bool operator==(const State &o) const
    {
        return sp == o.sp && eh == o.eh && gcstack == o.gcstack && excstack == o.excstack;
    }
};

__attribute__((noinline)) State state()
{
    jl_task_t *ct = jl_current_task;
    return {reinterpret_cast<uintptr_t>(__stack_pointer), ct->eh, ct->gcstack, jl_excstack_state(ct)};
}

unsigned checked_calls;

// Evaluates at the top level and checks the task's state is as before.
jl_value_t *checked(const std::string &source)
{
    State before = state();
    jl_value_t *v = ev(source);
    State after = state();
    if (!(before == after))
        fprintf(stderr, "eh fixture: state after %s: sp %+td eh %p -> %p gcstack %p -> %p excstack %zu -> %zu\n",
                source.c_str(), (ptrdiff_t)(after.sp - before.sp), (void *)before.eh, (void *)after.eh,
                (void *)before.gcstack, (void *)after.gcstack, before.excstack, after.excstack);
    require(before == after, "the task's state changed across a call");
    require(after.excstack == 0, "an exception was left on the exception stack");
    ++checked_calls;
    return v;
}

intptr_t evi(const std::string &source)
{
    jl_value_t *v = checked(source);
    require(jl_typeis(v, jl_long_type), "expected an Int");
    return jl_unbox_long(v);
}

void expect(const std::string &source, intptr_t expected)
{
    intptr_t got = evi(source);
    printf("  %s = %" PRIdPTR "\n", source.c_str(), got);
    if (got != expected) {
        fprintf(stderr, "eh fixture: %s = %" PRIdPTR ", expected %" PRIdPTR "\n", source.c_str(), got, expected);
        require(false, "wrong result");
    }
}

void expect_true(const std::string &source)
{
    printf("  %s\n", source.c_str());
    jl_value_t *v = checked(source);
    require(v == jl_true, source.c_str());
}

std::string call(const char *f, intptr_t k)
{
    return std::string(f) + "(" + std::to_string(k) + ")";
}

size_t world() { return jl_get_world_counter(); }

jl_method_instance_t *specialization(const std::string &signature)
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
    Status status;
};

Compiled request(const char *name, jl_method_instance_t *mi)
{
    Compiled c{};
    JL_GC_PUSH1(&mi);
    c.status = jl_wasm_compile_method(mi, world(), &c.entry, &c.stats);
    JL_GC_POP();
    const auto &s = c.stats;
    printf("compile %s status=\"%s\" inference_ms=%.3f ir_ms=%.3f passes_ms=%.3f emission_ms=%.3f rounds=%u"
           " object=%zu module=%zu direct=%u image=%u trampolines=%u retired=%u\n",
           name, status_message(c.status), s.inference_ns / 1e6, s.ir_ns / 1e6, s.passes_ns / 1e6,
           s.emission_ns / 1e6, s.emission_rounds, s.link.object_bytes, s.link.module_bytes, s.direct_calls,
           s.image_calls, s.trampolines, s.link.retired_slots);
    return c;
}

Compiled compile(const char *name, Status expected = Status::Ok)
{
    std::string sig = std::string("Tuple{typeof(") + name + "), Int}";
    Compiled c = request(name, specialization(sig));
    if (c.status != expected)
        fprintf(stderr, "eh fixture: %s: %s (symbol %s)\n", name, status_message(c.status), c.stats.link.symbol);
    require(c.status == expected, "compilation status");
    if (expected == Status::Ok)
        require(c.entry.ci && lookup(c.entry.ci, world()), "the compiled entry is not installed");
    return c;
}

jl_code_instance_t *dispatched(const std::string &call_tuple)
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

enum class Code { Interpreted, Image, Runtime };

Code code_of(const char *f)
{
    jl_code_instance_t *ci = dispatched(std::string("(") + f + ", 1)");
    if (ci == nullptr || jl_atomic_load_relaxed(&ci->invoke) == nullptr ||
        jl_atomic_load_relaxed(&ci->invoke) == jl_fptr_interpret_call_addr)
        return Code::Interpreted;
    if (jl_atomic_load_relaxed(&ci->flags) & JL_CI_FLAGS_FROM_IMAGE)
        return Code::Image;
    require(lookup(ci, world()) != nullptr, "compiled code that is neither the image's nor installed");
    return Code::Runtime;
}

void require_code(const char *f, Code expected)
{
    static const char *const names[] = {"interpreted", "image code", "run-time code"};
    Code got = code_of(f);
    printf("  %s runs %s\n", f, names[int(got)]);
    require(got == expected, "a fixture method does not run the code it should");
}

void load()
{
    ev("const EH_EH_OFFSET = " + std::to_string(offsetof(jl_task_t, eh)));
    ev("Base.include(Main, \"/eh/eh.jl\")");
}

// A throw in each kind of frame caught by each kind of frame. eh_kind numbers the
// exceptions: 1 ErrorException, 2 EhErr (a user type), 3 BoundsError from a checked access,
// 4 MethodError from a dynamic call, 5 DivideError; 6 returns normally.
void matrix()
{
    const char *throwers[] = {"interp_raise", "img_raise", "rt_raise"};
    const char *catchers[] = {"img_catch_interp", "img_catch_img", "img_catch_rt",
                              "rt_catch_interp", "rt_catch_img", "rt_catch_rt"};
    compile("rt_raise");
    Compiled ci = compile("rt_catch_interp");
    Compiled cm = compile("rt_catch_img");
    Compiled cr = compile("rt_catch_rt");
    require(ci.stats.trampolines >= 1, "rt_catch_interp does not reach interp_raise through jl_invoke");
    require(cm.stats.image_calls >= 1, "rt_catch_img does not call the image's img_raise directly");
    require(cr.stats.direct_calls >= 1, "rt_catch_rt does not call rt_raise directly");
    require_code("interp_raise", Code::Interpreted);
    require_code("img_raise", Code::Image);
    require_code("rt_raise", Code::Runtime);
    for (const char *c : catchers)
        require_code(c, c[0] == 'i' ? Code::Image : Code::Runtime);
    unsigned cases = 0;
    for (intptr_t k = 1; k <= 6; ++k) {
        for (const char *t : throwers) {
            // Caught by the interpreter.
            expect("try -" + call(t, k) + " catch e; eh_kind(e) end", k <= 5 ? k : -6);
            ++cases;
        }
        for (const char *c : catchers) {
            expect(call(c, k), k <= 5 ? k : -6);
            ++cases;
        }
        expect_true("length(current_exceptions()) == 0");
    }
    printf("throw x catch matrix: %u cases, the task's state unchanged after each\n", cases);
}

// try/catch/finally nested in a loop, rethrow, a throw from finally, the exception stack:
// the compiled result must be the interpreted one, and nothing may leak per iteration.
void handlers()
{
    const intptr_t small = 40, big = 30000;
    ev("empty!(PROBES)");
    intptr_t interp_small = evi(call("rt_loop", small));
    intptr_t interp_big = evi(call("rt_loop", big));
    intptr_t rethrown[7], finally_[7];
    for (int k = 1; k <= 6; ++k) {
        rethrown[k] = evi(call("rt_rethrow", k));
        finally_[k] = evi(call("rt_finally_throw", k));
    }
    compile("rt_loop_callee");
    compile("rt_loop");
    compile("rt_rethrow");
    compile("rt_finally_throw");
    require_code("rt_loop", Code::Runtime);
    expect(call("rt_loop", small), interp_small);
    ev("empty!(PROBES)");
    State before = state();
    expect(call("rt_loop", big), interp_big);
    require(state() == before, "the state changed across the loop");
    ev("show_probes() = (Core.println(\"  probe first: \", PROBES[1]); Core.println(\"  probe last:  \", PROBES[2]))");
    ev("show_probes()");
    expect_true("length(PROBES) == 2 && PROBES[1] == PROBES[2]");
    printf("try/finally nested in a loop: %" PRIdPTR " iterations, %" PRIdPTR " throws, no leak of stack, "
           "frames, handlers or exception stack\n", big, big - big / 4);
    for (int k = 1; k <= 6; ++k) {
        expect(call("rt_rethrow", k), rethrown[k]);
        expect(call("rt_finally_throw", k), finally_[k]);
    }
    const intptr_t want_rethrown[] = {0, 101, 2, 103, 104, 105, 0};
    const intptr_t want_finally[] = {0, 1111, 50211, 3111, 4111, 5111, 1};
    for (int k = 1; k <= 6; ++k)
        require(rethrown[k] == want_rethrown[k] && finally_[k] == want_finally[k], "an interpreted result is not the expected one");
    // Values assigned between throwing calls in a try, read in the catch: the native results.
    const intptr_t want_assigned[] = {102003060, 999991, 11000331, 102003061};
    for (int k = 0; k <= 3; ++k) {
        expect(call("rt_assign_catch", k), want_assigned[k]);
        expect(call("img_assign_catch", k), want_assigned[k]);
    }
    compile("rt_assign_catch");
    require_code("rt_assign_catch", Code::Runtime);
    require_code("img_assign_catch", Code::Image);
    for (int k = 0; k <= 3; ++k)
        expect(call("rt_assign_catch", k), want_assigned[k]);
    printf("values assigned in a try across a collection: as native in all three tiers\n");
    // What a catch reads from before its try (guest-jit-worlds/image.jl): the native results.
    const char *const pre[] = {"pre_catch", "pre_catch_obj", "pre_loop"};
    const intptr_t want_pre[][4] = {{52, 82, 80, 115}, {115, 272, 269, 346}, {1785, 2098, 2824, 658}};
    for (int f = 0; f < 3; ++f) {
        std::string rt = std::string("rt_") + pre[f], img = std::string("img_") + pre[f];
        for (int k = 0; k <= 3; ++k) {
            expect(call(rt.c_str(), k), want_pre[f][k]);
            expect(call(img.c_str(), k), want_pre[f][k]);
        }
        compile(rt.c_str());
        require_code(rt.c_str(), Code::Runtime);
        require_code(img.c_str(), Code::Image);
        for (int k = 0; k <= 3; ++k)
            expect(call(rt.c_str(), k), want_pre[f][k]);
    }
    printf("values from before a try, read in its catch: as native in all three tiers\n");
    expect_true("length(current_exceptions()) == 0");
}

void backtraces()
{
    ev("Base.include(Main, \"/eh/frames.jl\")");
    compile("rt_bt_outer");
    compile("rt_inl_outer");
    require_code("img_bt_mid", Code::Image);
    require_code("img_inl_outer", Code::Image);
    require_code("interp_bt_mid", Code::Interpreted);
    // Innermost first: the throw in rt_raise (run-time), then interpreted, image and
    // run-time frames, then the top level.
    ev("EH_BT = eh_frames(rt_bt_outer(2))");
    ev("eh_show(EH_BT)");
    expect_true("eh_frame_ok(EH_BT[1], rt_raise, 2) && eh_frame_ok(EH_BT[2], interp_bt_mid, 0) && "
                "eh_frame_ok(EH_BT[3], img_bt_mid, 0) && eh_frame_ok(EH_BT[4], rt_bt_outer, 2) && "
                "EH_BT[5][1] === Symbol(\"top-level scope\")");
    // The same through Base's error(): its interpreted frame comes first.
    ev("EH_BT1 = eh_frames(rt_bt_outer(1))");
    ev("eh_show(EH_BT1)");
    expect_true("EH_BT1[1][1] === :error && eh_frame_ok(EH_BT1[2], rt_raise, 1) && "
                "eh_frame_ok(EH_BT1[3], interp_bt_mid, 0)");
    // A throw inlined into run-time code and into image code shows the inlined frame.
    ev("EH_INL = eh_frames(try rt_inl_outer(2) catch; catch_backtrace() end)");
    ev("eh_show(EH_INL)");
    ev("EH_INL_IMG = eh_frames(try img_inl_outer(2) catch; catch_backtrace() end)");
    ev("eh_show(EH_INL_IMG)");
    expect_true("eh_frame_ok(EH_INL[1], eh_inl, 0, true) && eh_frame_ok(EH_INL[2], rt_inl_outer, 0)");
    expect_true("eh_frame_ok(EH_INL_IMG[1], eh_inl, 0, true) && eh_frame_ok(EH_INL_IMG[2], img_inl_outer, 0)");
    // The same trace from the run-time code's own catch, and current_exceptions' traces.
    expect_true("let e = try rt_raise(2) catch; current_exceptions() end; length(e) == 1 && e[1].exception === EhErr(2) end");
    expect_true("let s = try rt_raise(2) catch; eh_frames(current_exceptions()[1].backtrace) end; "
                "eh_frame_ok(s[1], rt_raise, 2) end");
    printf("backtraces: run-time frames show method, file and line between image and interpreted frames\n");
}

// A task suspended in a try of run-time code called from image code, called from an
// interpreted task body; collected while suspended; resumed, it is suspended by the host
// (a long compiled loop yields at its poll), then throws.
void suspended()
{
    compile("rt_spin");
    compile("rt_suspend");
    require_code("img_suspend_mid", Code::Image);
    require_code("eh_suspend_body", Code::Interpreted);
    ev("EH_ROOT[] = eh_task()");
    const char *expected[] = {nullptr, "42", "-2041", "(2, 43)"};
    for (int k = 1; k <= 3; ++k) {
        ev("EH_K[] = " + std::to_string(k) + "; EH_RESULT[] = nothing; "
           "EH_T[] = ccall(:jl_new_task, Any, (Any, Any, Int), eh_suspend_body, nothing, 0)");
        checked("eh_switch(EH_T[])");
        expect_true("EH_RESULT[] === nothing");
        for (int i = 0; i < 3; ++i) {
            ev("let a = Any[]; for i in 1:20000; push!(a, Base.RefValue{Int}(i)); end; end");
            jl_gc_collect(JL_GC_FULL);
        }
        ev("EH_MAILBOX[] = " + std::to_string(40 + k));
        uint64_t yields = jl_wasm_host_yield_count();
        checked("eh_switch(EH_T[])");
        uint64_t host = jl_wasm_host_yield_count() - yields;
        printf("  task %d resumed: %" PRIu64 " host suspensions inside the try\n", k, host);
        require(host >= 1, "the resumed task was not suspended by the host");
        expect_true(std::string("EH_RESULT[] == ") + expected[k]);
    }
    expect_true("length(current_exceptions()) == 0");
    printf("suspended mixed chain: switched out inside a try, collected, resumed, host-suspended, thrown\n");
}

void stack_overflow()
{
    compile("rt_deep");
    Compiled elided = compile("rt_so_elided");
    compile("rt_deep_throwy");
    Compiled caught = compile("rt_so_catch");
    printf("  object bytes: rt_so_elided %zu (no handler), rt_so_catch %zu\n", elided.stats.link.object_bytes,
           caught.stats.link.object_bytes);
    for (int i = 0; i < 2; ++i) {
        expect("try rt_so_elided(typemax(Int)) catch e; -10 * eh_kind(e) end", -70);
        expect("rt_so_elided(1000)", 1000);
        expect("rt_so_catch(typemax(Int))", -7);
        expect("rt_so_catch(1000)", 1000);
        expect("rt_so_catch(-1)", -2);
    }
    printf("stack overflow: caught by run-time code's own handler, and by an interpreted one\n");
}

void eh()
{
    load();
    State before = state();
    matrix();
    handlers();
    backtraces();
    suspended();
    stack_overflow();
    require(state() == before, "the task's state changed across the fixture");
    printf("exceptions: %u checked calls\n", checked_calls);
}

// The host interrupts once for each new value it reads here (host.mjs), while the module
// yields; compiled code yields at its loop polls.
int32_t interrupt_generation;
volatile int32_t interrupt_armed;

void interrupts()
{
    load();
    compile("rt_interrupt_loop");
    compile("rt_interrupt_elided");
    require_code("eh_interrupt_body", Code::Interpreted);
    ev("EH_ROOT[] = eh_task()");
    const char *expected[] = {nullptr, "6", "(:escaped, InterruptException())"};
    for (int i = 0; i < 4; ++i) {
        int k = 1 + i % 2;
        ev("EH_K[] = " + std::to_string(k) + "; EH_INTERRUPTED[] = nothing; "
           "EH_T[] = ccall(:jl_new_task, Any, (Any, Any, Int), eh_interrupt_body, nothing, 0)");
        interrupt_armed = ++interrupt_generation;
        uint64_t start = jl_hrtime();
        uint64_t yields = jl_wasm_host_yield_count();
        checked("eh_switch(EH_T[])");
        interrupt_armed = 0;
        printf("  %s interrupted after %.1f ms and %" PRIu64 " host suspensions\n",
               k == 1 ? "rt_interrupt_loop" : "rt_interrupt_elided", (jl_hrtime() - start) / 1e6,
               jl_wasm_host_yield_count() - yields);
        expect_true(std::string("EH_INTERRUPTED[] === ") + expected[k]);
        expect_true("length(current_exceptions()) == 0");
    }
    printf("interrupt at a loop poll of run-time code: caught by its try, or by the caller's where"
           " inference removed it\n");
}
}

int32_t install_action;

// The linear stack left above the limit when the host installs the module of a request.
static intptr_t install_headroom = INTPTR_MAX;

static intptr_t headroom()
{
    return reinterpret_cast<intptr_t>(__stack_pointer) - reinterpret_cast<intptr_t>(jl_wasm_stack_limit);
}


namespace {
// A request that failed has left no trace a caller could reach: no CodeInstance of the
// method has an entry, and the method still runs interpreted.
void require_unpublished(const char *f, jl_method_instance_t *mi)
{
    for (jl_code_instance_t *ci = jl_atomic_load_relaxed(&mi->cache); ci;
         ci = jl_atomic_load_relaxed(&ci->next)) {
        jl_callptr_t invoke = jl_atomic_load_relaxed(&ci->invoke);
        require(jl_atomic_load_relaxed(&ci->specptr.fptr) == nullptr, "a failed request left a specptr");
        require(invoke == nullptr || invoke == jl_fptr_interpret_call_addr, "a failed request left an invoke");
        require(lookup(ci, world()) == nullptr, "a failed request left installed code");
    }
    require_code(f, Code::Interpreted);
}

struct Outcome {
    Compiled compiled;
    jl_value_t *raised;
};

// A request that may raise; what it raised is kept for the caller to check.
Outcome attempt(const char *name, jl_method_instance_t *mi)
{
    Outcome o{};
    JL_GC_PUSH1(&mi);
    JL_TRY {
        o.compiled = request(name, mi);
    }
    JL_CATCH {
        o.raised = jl_current_exception(jl_current_task);
    }
    JL_GC_POP();
    if (o.raised) {
        printf("  %s raised ", name);
        jl_static_show(JL_STDOUT, o.raised);
        printf("\n");
    }
    return o;
}

void **fill_libc()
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

void free_libc(void **first)
{
    while (first != nullptr) {
        void **next = static_cast<void **>(*first);
        free(first);
        first = next;
    }
}

// Takes every free cell of the small pool classes (single-object svecs, so no failed
// allocation leaves a partial object behind), pass after pass until one takes nothing,
// chaining them from CEILING_HOLD. With libc's heap already full, the next allocation
// that needs a new pool page fails.
size_t fill_pools()
{
    jl_array_t *hold = reinterpret_cast<jl_array_t *>(jl_get_global(jl_main_module, jl_symbol("CEILING_HOLD")));
    size_t taken = 0;
    for (size_t pass_taken = 1; pass_taken > 0;) {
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
                    require(jl_current_exception(jl_current_task) == jl_memory_exception,
                            "filling the pools raised something else");
                    full = true;
                }
            }
        }
        taken += pass_taken;
    }
    return taken;
}

void compiler_failures()
{
    load();
    // Allocation failures, starting with the process's first request, before the backend is
    // initialized: with the memory full but for a margin, a request fails in inference, which
    // is recoverable, or is refused before it generates code (wasm-jit.cpp, MemoryHeadroom),
    // until the margin is enough. cf_oom is inferred inside the request; cf_oom_emit is
    // inferred first. After each failure, with the memory released, a method that was never
    // compiled compiles, and the failed one still runs interpreted.
    unsigned known_good = 0;
    for (const char *f : {"cf_oom", "cf_oom_emit"}) {
        jl_method_instance_t *mi = specialization(std::string("Tuple{typeof(") + f + "), Int}");
        if (strcmp(f, "cf_oom_emit") == 0)
            require(jl_type_infer(mi, world(), SOURCE_MODE_ABI, 0) != nullptr, "cf_oom_emit was not inferred");
        unsigned failures = 0;
        bool compiled = false;
        for (size_t margin_bytes = 64 * 1024; !compiled && margin_bytes <= 64 * 1024 * 1024;
             margin_bytes += margin_bytes / 2) {
            jl_gc_collect(JL_GC_FULL);
            // Volatile, so that the compiler keeps the allocation it would otherwise elide.
            void *volatile margin = malloc(margin_bytes);
            require(margin != nullptr, "no room for the margin");
            void **libc = fill_libc();
            size_t cells = fill_pools();
            free(margin);
            Outcome o = attempt(f, mi);
            jl_array_ptr_set(reinterpret_cast<jl_array_t *>(jl_get_global(jl_main_module, jl_symbol("CEILING_HOLD"))),
                             0, jl_nothing);
            free_libc(libc);
            jl_gc_collect(JL_GC_FULL);
            const CompileStats &st = o.compiled.stats;
            const char *stage = o.compiled.status == Status::NoIR ? "in inference"
                              : o.compiled.status == Status::OutOfMemory && !st.ir_ns ? "before code generation"
                              : st.emission_ns ? "after emission" : "in code generation";
            printf("  %s: %zu KiB free, %zu pool cells taken: %s, %s\n", f, margin_bytes / 1024, cells,
                   o.raised ? "raised" : status_message(o.compiled.status), stage);
            require(!o.raised, "an allocation failure escaped the request");
            compiled = o.compiled.status == Status::Ok;
            if (!compiled) {
                require(o.compiled.status == Status::NoIR ||
                        (o.compiled.status == Status::OutOfMemory && !st.ir_ns),
                        "a request failed after it started to generate code");
                ++failures;
                require_unpublished(f, mi);
                std::string good = "cf_good_" + std::to_string(++known_good);
                ev(good + "(k::Int) = k + " + std::to_string(known_good));
                compile(good.c_str());
                expect(call(good.c_str(), 4), 4 + known_good);
                expect(call(f, 4), 45);
            }
        }
        require(failures >= 1, "no allocation failure");
        if (!compiled)
            compile(f);
        require_code(f, Code::Runtime);
        expect(call(f, 4), 45);
        printf("allocation failure: %u requests for %s failed before generating code, nothing published, "
               "a new method compiled after each, the same method compiled next\n", failures, f);
    }

    // A request the linker refuses: the llvmcall's function is defined nowhere.
    jl_method_instance_t *mi = specialization("Tuple{typeof(cf_unsupported), Int}");
    Outcome o = attempt("cf_unsupported", mi);
    require(!o.raised && o.compiled.status == Status::Unresolved, "cf_unsupported was not refused");
    require_unpublished("cf_unsupported", mi);
    expect("cf_unsupported(4)", 5);
    compile("cf_after");
    expect("cf_after(4)", 44);
    printf("unresolved function: refused, still interpreted, the compiler usable next\n");

    // The engine refuses the module.
    mi = specialization("Tuple{typeof(cf_refused), Int}");
    install_action = 1;
    o = attempt("cf_refused", mi);
    require(install_action == 0, "the host did not install");
    require(!o.raised && o.compiled.status == Status::Instantiate, "the refused module was not reported");
    require_unpublished("cf_refused", mi);
    expect("cf_refused(4)", 12);
    compile("cf_refused");
    expect("cf_refused(4)", 12);
    printf("engine refusal: reported, nothing published, the same method compiled next\n");

    // An interrupt pending when the request starts, and one delivered while the host
    // installs: each is raised once the request has published and released the compiler.
    const char *interrupted[] = {"cf_pending", "cf_install"};
    const intptr_t results[] = {20, 28};
    for (int i = 0; i < 2; ++i) {
        mi = specialization(std::string("Tuple{typeof(") + interrupted[i] + "), Int}");
        if (i == 0)
            jl_wasm_interrupt();
        else
            install_action = 2;
        o = attempt(interrupted[i], mi);
        printf("  %s: %s\n", interrupted[i], status_message(o.compiled.status));
        require(o.raised == jl_interrupt_exception, "the interrupt was not raised by the request");
        require_code(interrupted[i], Code::Runtime);
        expect(call(interrupted[i], 4), results[i]);
    }
    compile("cf_last");
    expect("cf_last(4)", 52);
    printf("interrupt during a request: raised when it returns, after publication\n");
    expect_true("length(current_exceptions()) == 0");
}
}

extern "C" __attribute__((export_name("eh_install_action"))) int32_t eh_install_action()
{
    intptr_t h = headroom();
    if (h < install_headroom)
        install_headroom = h;
    int32_t action = install_action;
    install_action = 0;
    return action;
}

extern "C" __attribute__((export_name("eh_interrupt_armed"))) int32_t eh_interrupt_armed()
{
    return interrupt_armed;
}

namespace {
// The linear stack a call takes, by painting the free part of the running task's stack and
// finding the lowest word the call changed.
constexpr uint32_t Paint = 0xa5c3e1f7u;

uintptr_t stack_low()
{
    jl_task_t *ct = jl_current_task;
    require(ct->ctx.stkbuf != nullptr, "the task has no stack buffer");
    return reinterpret_cast<uintptr_t>(ct->ctx.stkbuf);
}

__attribute__((noinline)) void paint()
{
    uintptr_t low = (stack_low() + 15) & ~uintptr_t(15);
    auto *p = reinterpret_cast<volatile uint32_t *>(low);
    auto *end = reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uintptr_t>(__stack_pointer) - 1024);
    while (p < end)
        *p++ = Paint;
}

size_t used_since(uintptr_t sp)
{
    uintptr_t low = (stack_low() + 15) & ~uintptr_t(15);
    auto *p = reinterpret_cast<volatile uint32_t *>(low);
    while (reinterpret_cast<uintptr_t>(p) < sp && *p == Paint)
        ++p;
    return sp - reinterpret_cast<uintptr_t>(p);
}

// The compiler's stack (wasm-jit.cpp), which nothing uses between requests.
uintptr_t compiler_stack_low()
{
    return reinterpret_cast<uintptr_t>(__stack_low) + 16;
}

uintptr_t compiler_stack_top()
{
    return compiler_stack_low() + jl_wasm_compiler_stack_size;
}

void paint_compiler_stack()
{
    auto *p = reinterpret_cast<volatile uint32_t *>(compiler_stack_low());
    while (reinterpret_cast<uintptr_t>(p) < compiler_stack_top())
        *p++ = Paint;
}

size_t compiler_stack_used()
{
    auto *p = reinterpret_cast<volatile uint32_t *>(compiler_stack_low());
    while (reinterpret_cast<uintptr_t>(p) < compiler_stack_top() && *p == Paint)
        ++p;
    return compiler_stack_top() - reinterpret_cast<uintptr_t>(p);
}

// The linear stack inference and the rest of the request take, for the largest fixture
// functions; run with a small engine stack, it finds what the engine stack must hold.
void stack_use()
{
    load();
    jl_task_t *ct = jl_current_task;
    uintptr_t sp = reinterpret_cast<uintptr_t>(__stack_pointer);
    printf("  layout: linear stack from %zu, data ends at %zu; compiler's stack %zu KiB\n", (size_t)__stack_low,
           (size_t)__data_end, jl_wasm_compiler_stack_size / 1024);
    require((uintptr_t)__stack_low < (uintptr_t)__data_end, "the linear stack is not below the data");
    printf("  stack: buffer %zu KiB, %zu KiB above the limit, %zu KiB below the pointer\n", ct->ctx.bufsz / 1024,
           (size_t)(sp - reinterpret_cast<uintptr_t>(jl_wasm_stack_limit)) / 1024, (size_t)(sp - stack_low()) / 1024);
    for (const char *f : {"rt_finally_throw", "rt_loop", "rt_raise"}) {
        jl_method_instance_t *mi = specialization(std::string("Tuple{typeof(") + f + "), Int}");
        JL_GC_PUSH1(&mi);
        paint();
        sp = reinterpret_cast<uintptr_t>(__stack_pointer);
        uint64_t start = jl_hrtime();
        jl_code_instance_t *ci = jl_type_infer(mi, world(), SOURCE_MODE_ABI, 0);
        size_t inference = used_since(sp);
        uint64_t inferred = jl_hrtime();
        paint();
        paint_compiler_stack();
        Compiled c = request(f, mi);
        size_t request_bytes = used_since(sp);
        size_t compiler_bytes = compiler_stack_used();
        JL_GC_POP();
        printf("  %s: inference %zu bytes of linear stack (%.0f ms, %s), request after inference %zu bytes of the"
               " task's stack and %zu of the compiler's, %s\n",
               f, inference, (inferred - start) / 1e6, ci ? "inferred" : "failed", request_bytes, compiler_bytes,
               status_message(c.status));
        require(compiler_bytes < jl_wasm_compiler_stack_size / 2, "the compiler's stack is less than twice the use");
        // With a small engine stack inference may overflow; it fails, and so does the request.
        require(c.status == Status::Ok || (ci == nullptr && c.status == Status::NoIR), "the request failed");
    }
    printf("stack use: measured\n");
}
}

namespace {
// Requests made with little stack left above the limit, through compilation on first call
// (the host sets JULIA_WASM_COMPILE_ALL to Main): sd_recur, itself compiled, recurses until a
// chosen part of the stack is left, then calls a method inferred beforehand, so that what
// runs there is the part of the compiler that does not meter its stack. That part runs on the
// compiler's own stack, so the depth of the task does not matter to it.
void stack_deep()
{
    load();
    jl_core_module->compile = JL_OPTIONS_COMPILE_MIN;
    jl_base_module->compile = JL_OPTIONS_COMPILE_MIN;
    jl_options.compile_enabled = JL_OPTIONS_COMPILE_ON;
    ev("EH_TARGET[] = sd_noop");
    expect("sd_recur(3, 4)", 4);
    require_code("sd_noop", Code::Runtime);
    // The deepest recursion that fits, by bisection on StackOverflowError.
    intptr_t top = headroom();
    size_t lo = 1, hi = 1 << 22;
    while (hi - lo > 1) {
        size_t mid = (lo + hi) / 2;
        jl_value_t *r = jl_eval_string(("sd_recur(" + std::to_string(mid) + ", 4)").c_str());
        if (r)
            lo = mid;
        else {
            require(jl_exception_occurred() == jl_stackovf_exception, "the probe raised something else");
            jl_exception_clear();
            hi = mid;
        }
    }
    double frame = double(top) / double(lo);
    printf("  sd_recur: at most %zu frames from %zd bytes above the limit, %.0f bytes each\n", lo, top, frame);
    const size_t headrooms[] = {512 * 1024, 192 * 1024, 96 * 1024, 32 * 1024, 4 * 1024, 0};
    int i = 0;
    for (size_t h : headrooms) {
        std::string name = "sd_" + std::to_string(++i);
        if (double(h) / frame >= double(lo - 1)) {
            printf("  %s: %zu bytes is more than the stack has\n", name.c_str(), h);
            continue;
        }
        jl_method_instance_t *mi = specialization("Tuple{typeof(" + name + "), Int}");
        require(jl_type_infer(mi, world(), SOURCE_MODE_ABI, 0) != nullptr, "inference failed");
        size_t n = lo - 1 - size_t(double(h) / frame);
        ev("EH_TARGET[] = " + name);
        install_headroom = INTPTR_MAX;
        jl_value_t *r = jl_eval_string(("sd_recur(" + std::to_string(n) + ", 4)").c_str());
        if (!r) {
            printf("  %s at depth %zu (about %zu bytes left): raised ", name.c_str(), n, h);
            jl_static_show(JL_STDOUT, jl_exception_occurred());
            printf("\n");
            jl_exception_clear();
            continue;
        }
        Code code = code_of(name.c_str());
        printf("  %s at depth %zu (about %zu bytes left): %s, %zd bytes of the compiler's stack left at installation\n",
               name.c_str(), n, h,
               code == Code::Runtime ? "compiled" : "left to the interpreter",
               install_headroom == INTPTR_MAX ? (intptr_t)-1 : install_headroom);
        require(jl_unbox_long(r) == 8 + i, "wrong result");
        // Inference runs on the task's metered stack: with too little of it left, it overflows
        // there, its handler catches that, and the method stays interpreted.
        require(code == Code::Runtime || h < 32 * 1024, "a request made deep in the task's stack was not compiled");
        expect(call(name.c_str(), 4), 8 + i);
    }
    jl_options.compile_enabled = JL_OPTIONS_COMPILE_MIN;
    printf("deep requests: the task and the compiler are usable after each\n");
}
}

namespace {
// The N-th C++ allocation of the process's first request fails, while it generates, links or
// installs code (EH_FAIL_AT=N): the process ends with a message (check-jit-worlds.sh checks it).
// If the request makes fewer allocations it compiles, and the mode says so.
void fatal_allocation()
{
    load();
    const char *at = getenv("EH_FAIL_AT");
    require(at != nullptr, "EH_FAIL_AT is not set");
    jl_wasm_jit_failing_allocation = strtoull(at, nullptr, 10);
    jl_method_instance_t *mi = specialization("Tuple{typeof(cf_after), Int}");
    Compiled c = request("cf_after", mi);
    require(c.status == Status::Ok, "the request failed without ending the process");
    printf("eh-fatal: the request made fewer than %s allocations\n", at);
}

// A frame that overruns the compiler's stack leaves linear memory and traps
// (check-jit-worlds.sh checks the trap); it never reaches what lies below the stack.
__attribute__((noinline)) void overrun(void *depth)
{
    volatile char frame[4096];
    for (size_t i = 0; i < sizeof(frame); i += 64)
        frame[i] = 1;
    size_t &n = *static_cast<size_t *>(depth);
    if (++n < 1u << 20)
        overrun(depth);
    frame[0] = 2;
}

void compiler_stack_overrun()
{
    size_t depth = 0;
    printf("eh-overrun: from %zu bytes of stack above address %zu\n", jl_wasm_compiler_stack_size,
           (size_t)__stack_low);
    fflush(stdout);
    jl_wasm_on_compiler_stack(overrun, &depth);
    require(false, "an overrun of the compiler's stack did not trap");
}

// An interrupt is forced through a deferral when it follows others that are still deferred
// (signal-handling.c, jl_check_force_sigint; raising one starts the count again). Four are
// taken and deferred under a deferral held around the request, as interrupts arriving in
// quick succession while the compiler runs are; one more, pending when the request starts,
// is taken at its first poll and forced. The request raises it whether inference's handler
// caught it or not, and the compiler is usable next. No host can interrupt during a request:
// the guest does not yield to it while signals are deferred (signals-wasi.c).
void forced_interrupt()
{
    load();
    jl_method_instance_t *mi = specialization("Tuple{typeof(rt_loop), Int}");
    JL_GC_PUSH1(&mi);
    jl_ptls_t ptls = jl_current_task->ptls;
    JL_SIGATOMIC_BEGIN();
    // An interrupt is taken only where a handler can catch it.
    bool raised = false;
    JL_TRY {
        for (int i = 0; i < 4; ++i) {
            jl_wasm_interrupt();
            jl_wasm_safepoint_poll(ptls);
        }
    }
    JL_CATCH {
        raised = true;
    }
    require(!raised, "an interrupt was raised under the deferral");
    uint32_t forced = jl_wasm_interrupts_forced;
    jl_wasm_interrupt();
    Outcome o = attempt("rt_loop", mi);
    JL_SIGATOMIC_END();
    printf("  rt_loop: %s, %u interrupts forced\n", status_message(o.compiled.status),
           jl_wasm_interrupts_forced - forced);
    require(jl_wasm_interrupts_forced != forced, "no interrupt was forced");
    require(o.raised == jl_interrupt_exception, "the forced interrupt was not raised by the request");
    JL_GC_POP();
    if (o.compiled.status != Status::Ok)
        require_unpublished("rt_loop", mi);
    compile("cf_after");
    expect("cf_after(4)", 44);
    printf("forced interrupt during a request: raised by the request, the compiler usable next\n");
}
}

extern "C" int check_jit_eh(int argc, char **argv)
{
    const char *mode = argc > 0 ? argv[0] : "eh";
    if (strcmp(mode, "eh") == 0)
        eh();
    else if (strcmp(mode, "eh-interrupt") == 0)
        interrupts();
    else if (strcmp(mode, "eh-compiler") == 0)
        compiler_failures();
    else if (strcmp(mode, "eh-stack-use") == 0)
        stack_use();
    else if (strcmp(mode, "eh-stack-deep") == 0)
        stack_deep();
    else if (strcmp(mode, "eh-fatal") == 0)
        fatal_allocation();
    else if (strcmp(mode, "eh-overrun") == 0)
        compiler_stack_overrun();
    else if (strcmp(mode, "eh-force") == 0)
        forced_interrupt();
    else
        require(false, "unknown mode");
    puts("guest-jit-eh: ok");
    return 0;
}
