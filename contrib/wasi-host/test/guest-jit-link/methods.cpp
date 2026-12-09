// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "jitlayers.h"
#include "wasm-jit.h"
#include <inttypes.h>

using namespace jl_wasm_jit;

#ifdef _P64
#define FIXTURE_INT "Core.Int64"
#else
#define FIXTURE_INT "Core.Int32"
#endif

static void require(bool condition, const char *description)
{
    if (!condition) {
        fprintf(stderr, "method fixture: %s\n", description);
        if (auto *ex = jl_exception_occurred()) {
            jl_static_show(JL_STDERR, ex);
            fputc('\n', stderr);
        }
        abort();
    }
}

static jl_method_instance_t *specialize(const char *name, size_t world)
{
    jl_value_t *fn = jl_get_global(jl_main_module, jl_symbol(name));
    require(fn != nullptr, "missing runtime-defined method");
    jl_value_t *types[] = {jl_typeof(fn), reinterpret_cast<jl_value_t *>(jl_long_type)};
    jl_value_t *signature = reinterpret_cast<jl_value_t *>(jl_apply_tuple_type_v(types, 2));
    JL_GC_PUSH1(&signature);
    auto mi = jl_get_specialization1(reinterpret_cast<jl_tupletype_t *>(signature), world);
    JL_GC_POP();
    require(mi && jl_is_method_instance(mi), "no method specialization");
    return reinterpret_cast<jl_method_instance_t *>(mi);
}

static Entry compile(const char *name, size_t world, Status expected = Status::Ok)
{
    jl_method_instance_t *mi = specialize(name, world);
    JL_GC_PUSH1(&mi);
    Entry entry;
    CompileStats stats;
    Status status = jl_wasm_compile_method(mi, world, &entry, &stats);
    JL_GC_POP();
    printf("%s %s %s\n", name, status_message(status), stats.link.symbol);
    require(status == expected, "compilation status");
    if (status != Status::Ok) {
        require(!entry.ci && !entry.specptr && !entry.invoke, "failure published an entry");
        require(stats.link.retired_slots == (expected == Status::Instantiate ? 2 : 0), "unexpected retired slots");
        return entry;
    }
    printf("method=%s world=%zu slot=%" PRIuPTR " inference_ns=%" PRIu64 " ir_ns=%" PRIu64
           " passes_ns=%" PRIu64 " emission_ns=%" PRIu64 " prepare_ns=%" PRIu64
           " host_compile_ns=%" PRIu64 " instantiate_ns=%" PRIu64 " object=%zu module=%zu\n",
           name, world, entry.specptr, stats.inference_ns, stats.ir_ns, stats.passes_ns,
           stats.emission_ns, stats.link.prepare_ns, stats.link.host_compile_ns,
           stats.link.host_instantiate_ns, stats.link.object_bytes, stats.link.module_bytes);
    for (unsigned kind = 0; kind < std::size(stats.link.relocations); ++kind)
        if (stats.link.relocations[kind])
            printf("reloc %s %u\n", llvm::wasm::relocTypetoString(kind).data(), stats.link.relocations[kind]);
    require(entry.ci && entry.specptr && entry.invoke && entry.api == JL_INVOKE_SPECSIG, "missing specialized ABI");
    require(lookup(entry.ci, world) && lookup(entry.ci, world)->specptr == entry.specptr, "entry unavailable");
    return entry;
}

static jl_method_instance_t *reentrant_mi;
static size_t reentrant_world;

// The host calls this while it is installing a module, as a re-entrant callback would.
extern "C" __attribute__((export_name("runtime_reentrant_compile"))) int32_t runtime_reentrant_compile()
{
    if (!reentrant_mi)
        return -1;
    Entry entry;
    CompileStats stats;
    Status status = jl_wasm_compile_method(reentrant_mi, reentrant_world, &entry, &stats);
    require(status != Status::Busy || (!entry.ci && !entry.specptr), "busy request published an entry");
    return int32_t(status);
}

// Specialized entries take the image's calling convention (the task's GC stack first), so
// the check enters them as Julia does, through their boxed entries.
static jl_value_t *call(const char *name, const Entry &entry, intptr_t x)
{
    jl_value_t *f = jl_get_global(jl_main_module, jl_symbol(name));
    jl_value_t *argument = jl_box_long(x);
    JL_GC_PUSH1(&argument);
    jl_value_t *result = reinterpret_cast<jl_callptr_t>(entry.invoke)(f, &argument, 1, entry.ci);
    JL_GC_POP();
    return result;
}

static void check(const Entry &literal, const Entry &callee, const Entry &caller)
{
    const uint64_t start = jl_hrtime();
    require(strcmp(jl_string_ptr(call("runtime_literal", literal, 0)), "runtime literal") == 0, "wrong literal");
    require(strcmp(jl_string_ptr(call("runtime_literal", literal, 1)), "second literal") == 0, "wrong second literal");
    require(jl_unbox_long(call("runtime_callee", callee, 40)) == 41 &&
            jl_unbox_long(call("runtime_caller", caller, 40)) == 42 &&
            jl_unbox_long(call("runtime_caller", caller, -4)) == -2, "wrong direct call");
    require(jl_unbox_long(call("runtime_callee", callee, 1000)) == 1001, "wrong result through boxed runtime call");
    printf("call_ns=%" PRIu64 "\n", jl_hrtime() - start);
}

extern "C" {
JL_DLLEXPORT void jl_install_sigint_handler(void);
JL_DLLEXPORT void jl_exit_on_sigint(int on);
JL_DLLEXPORT jl_value_t *jl_get_excstack(jl_task_t *task, int include_bt, int max_entries);
JL_DLLEXPORT jl_value_t *jl_lookup_code_address(void *ip, int skipC);
void jl_wasm_set_root_suspendable(int suspendable);
}

static int32_t interrupt_generation;
static volatile int32_t interrupt_armed;

// The host interrupts once for each value other than 0 it reads here, while the
// module waits for it at a yield (host.mjs).
extern "C" __attribute__((export_name("runtime_interrupt_armed"))) int32_t runtime_interrupt_armed()
{
    return interrupt_armed;
}

static intptr_t spin_model(intptr_t n)
{
    uintptr_t s = 0;
    for (intptr_t i = 0; i < n; ++i)
        s = (s * 31) ^ uintptr_t(i);
    return intptr_t(s);
}

static intptr_t callloop_model(intptr_t n)
{
    uintptr_t s = 0;
    for (intptr_t i = 0; i < n; ++i)
        s ^= uintptr_t(i) * 3 + 1;
    return intptr_t(s);
}

static intptr_t fib_model(intptr_t n) { return n < 2 ? n : fib_model(n - 1) + fib_model(n - 2); }

// Runs `name`'s installed entry directly, so nothing but the code compiled here
// runs Julia code: once to completion, which must give the model's value and
// leave the task's frame chain as it was, and once with an interrupt requested,
// which must raise InterruptException at one of its polls with the method's own
// CodeInstance as the innermost compiled frame of the trace. The host delivers
// the interrupt only once the module yields to it, which compiled code does
// only at a poll of a loop or of a call (signals-wasi.c), so it is not taken
// at the entry safepoint.
static void interrupt_entry(const char *name, const Entry &entry, intptr_t small, intptr_t expected, intptr_t big,
                            bool recursive = false)
{
    auto fn = [&](intptr_t x) { return jl_unbox_long(call(name, entry, x)); };
    jl_task_t *ct = jl_current_task;
    jl_value_t *exc = nullptr, *bt = nullptr;
    JL_GC_PUSH2(&exc, &bt);
    jl_gcframe_t *frames = ct->gcstack;
    require(fn(small) == expected, "wrong result of an installed loop");
    require(ct->gcstack == frames, "an installed method left its frame record linked");
    interrupt_armed = ++interrupt_generation;
    const uint64_t start = jl_hrtime();
    intptr_t result = 0;
    JL_TRY {
        result = fn(big);
    }
    JL_CATCH {
        jl_value_t *st = jl_get_excstack(ct, 1, 1);
        exc = jl_array_ptr_ref((jl_array_t*)st, 0);
        bt = jl_array_ptr_ref((jl_array_t*)st, 1);
    }
    const uint64_t elapsed = jl_hrtime() - start;
    interrupt_armed = 0;
    if (!exc)
        printf("%s(%" PRIdPTR ") returned %" PRIdPTR " without an interrupt\n", name, big, result);
    require(exc == jl_interrupt_exception, "the installed method was not interrupted");
    auto *data = jl_array_data((jl_array_t*)bt, jl_bt_element_t);
    size_t n = jl_array_nrows((jl_array_t*)bt), compiled = 0, interpreted = 0, own = 0;
    jl_value_t *innermost = nullptr;
    printf("%s interrupted after %.1f ms; trace:", name, elapsed / 1e6);
    for (size_t i = 0; i < n; i += jl_bt_entry_size(data + i)) {
        if (!jl_bt_is_native(data + i)) {
            ++interpreted;
            continue;
        }
        jl_svec_t *frs = (jl_svec_t*)jl_lookup_code_address((void*)data[i].uintptr, 0);
        for (size_t j = 0; j < jl_svec_len(frs); j++) {
            jl_svec_t *f = (jl_svec_t*)jl_svecref(frs, j);
            jl_value_t *code = jl_svecref(f, 3);
            if (code == jl_nothing)
                continue;
            ++compiled;
            own += code == (jl_value_t*)entry.ci;
            if (!innermost)
                innermost = code;
            if (compiled <= 4)
                printf(" %s", jl_symbol_name((jl_sym_t*)jl_svecref(f, 0)));
        }
    }
    printf(" (%zu compiled frames, %zu of %s's CodeInstance, %zu interpreted)\n", compiled, own, name, interpreted);
    require(innermost == (jl_value_t*)entry.ci, "the interrupted method is not the trace's innermost frame");
    require(interpreted == 0, "an interpreted frame ran");
    require(recursive ? own > 1 && own == compiled : own == 1, "the trace does not show the interrupted frames");
    JL_GC_POP();
    jl_gc_collect(JL_GC_FULL);
    frames = ct->gcstack;
    require(fn(small) == expected && ct->gcstack == frames, "the installed method failed after an interrupt");
}

static int check_interrupts(size_t world)
{
    Entry spin = compile("runtime_spin", world);
    Entry step = compile("runtime_step", world);
    Entry callloop = compile("runtime_callloop", world);
    Entry fib = compile("runtime_fib", world);
    require(step.specptr != 0, "missing callee");
    jl_install_sigint_handler();
    jl_exit_on_sigint(0);
    jl_wasm_set_root_suspendable(1);
    const intptr_t big = intptr_t(~uintptr_t(0) >> 1);
    interrupt_entry("runtime_spin", spin, 1000, spin_model(1000), big);
    interrupt_entry("runtime_callloop", callloop, 1000, callloop_model(1000), big);
    interrupt_entry("runtime_fib", fib, 20, fib_model(20), 60, true);
    puts("guest runtime compilation: interrupts of installed loops and recursion passed");
    return 0;
}

extern "C" int check_runtime_methods(int argc, char **argv)
{
    require(jl_typeinf_func != nullptr, "inference was not initialized");
    jl_set_type_infer_preserve_ir(1);
    require(jl_eval_string(
        "function runtime_literal(x::" FIXTURE_INT ")\n"
        "    if x === 0\n"
        "        return \"runtime literal\"\n"
        "    end\n"
        "    return \"second literal\"\n"
        "end\n"
        "function runtime_callee(x::" FIXTURE_INT ")\n"
        "    Base.@noinline\n"
        "    Core.Intrinsics.add_int(x, 1)\n"
        "end\n"
        "runtime_caller(x::" FIXTURE_INT ") = Core.Intrinsics.add_int(runtime_callee(x), 1)\n"
        ) && !jl_exception_occurred(), "defining Julia methods failed");
    size_t world = jl_get_world_counter();
    if (argc > 0 && strcmp(argv[0], "interrupt") == 0) {
        require(jl_eval_string(
            "function runtime_spin(n::" FIXTURE_INT ")\n"
            "    s = 0; i = 0\n"
            "    while Core.Intrinsics.slt_int(i, n)\n"
            "        s = Core.Intrinsics.xor_int(Core.Intrinsics.mul_int(s, 31), i)\n"
            "        i = Core.Intrinsics.add_int(i, 1)\n"
            "    end\n"
            "    s\n"
            "end\n"
            "function runtime_step(x::" FIXTURE_INT ")\n"
            "    Base.@noinline\n"
            "    Core.Intrinsics.add_int(Core.Intrinsics.mul_int(x, 3), 1)\n"
            "end\n"
            "function runtime_callloop(n::" FIXTURE_INT ")\n"
            "    s = 0; i = 0\n"
            "    while Core.Intrinsics.slt_int(i, n)\n"
            "        s = Core.Intrinsics.xor_int(s, runtime_step(i))\n"
            "        i = Core.Intrinsics.add_int(i, 1)\n"
            "    end\n"
            "    s\n"
            "end\n"
            "runtime_fib(n::" FIXTURE_INT ") = Core.Intrinsics.slt_int(n, 2) ? n :\n"
            "    Core.Intrinsics.add_int(runtime_fib(Core.Intrinsics.sub_int(n, 1)), runtime_fib(Core.Intrinsics.sub_int(n, 2)))\n"
            ) && !jl_exception_occurred(), "defining Julia methods failed");
        return check_interrupts(jl_get_world_counter());
    }
    if (argc > 0 && strcmp(argv[0], "legacy") == 0) {
        compile("runtime_literal", world, Status::Unavailable);
        return 0;
    }
    reentrant_mi = specialize("runtime_callee", world);
    reentrant_world = world;
    if (argc > 0 && strcmp(argv[0], "retry") == 0)
        compile("runtime_literal", world, Status::Instantiate);
    Entry literal = compile("runtime_literal", world);
    Entry callee = compile("runtime_callee", world);
    Entry caller = compile("runtime_caller", world);
    check(literal, callee, caller);
    jl_gc_collect(JL_GC_FULL);
    check(literal, callee, caller);
    require(compile("runtime_caller", world).specptr == caller.specptr, "retry reinstalled published code");
    puts("guest runtime compilation passed before and after full GC");
    return 0;
}
