// This file is a part of Julia. License is MIT: https://julialang.org/license

// Foreign calls and callbacks from code compiled at run time: the C++ side of the fixture.
// It loads ffi.jl from /ffi into the image built from image.jl and runs one mode; ffi.jl
// asks for compilation through jitffi_compile and checks results against the C oracles
// (jitffi.c) and the same methods interpreted and in the image.

#include "jitlayers.h"
#include "wasm-jit.h"
#include <inttypes.h>
#include <string.h>
#include <string>

using namespace jl_wasm_jit;

extern "C" JL_DLLEXPORT uint64_t jl_wasm_host_yield_count(void) JL_NOTSAFEPOINT;

namespace {
CompileStats last;
Status last_status;

[[noreturn]] void fail(const char *what)
{
    fprintf(stderr, "guest-jit-ffi: %s\n", what);
    if (auto *ex = jl_exception_occurred()) {
        jl_static_show(JL_STDERR, ex);
        fputc('\n', stderr);
    }
    abort();
}

jl_method_instance_t *specialization(jl_value_t *signature)
{
    jl_value_t *mi = jl_get_specialization1(reinterpret_cast<jl_tupletype_t *>(signature), jl_get_world_counter());
    if (!mi || !jl_is_method_instance(mi))
        fail("no method specialization");
    return reinterpret_cast<jl_method_instance_t *>(mi);
}
}

extern "C" __attribute__((visibility("default"))) int32_t jitffi_compile(void *signature)
{
    auto *sig = static_cast<jl_value_t *>(signature);
    jl_method_instance_t *mi = specialization(sig);
    Entry entry;
    size_t world = jl_get_world_counter();
    JL_GC_PUSH1(&mi);
    last_status = jl_wasm_compile_method(mi, world, &entry, &last);
    JL_GC_POP();
    const auto &s = last;
    printf("compile ");
    jl_static_show(JL_STDOUT, sig);
    printf(" status=%d \"%s\"%s%s inference_ms=%.3f ir_ms=%.3f passes_ms=%.3f emission_ms=%.3f"
           " prepare_ms=%.3f host_compile_ms=%.3f instantiate_ms=%.3f object=%zu module=%zu"
           " code=%llu direct=%u image=%u trampolines=%u\n",
           int(last_status), status_message(last_status), s.link.symbol[0] ? " symbol=" : "", s.link.symbol,
           s.inference_ns / 1e6, s.ir_ns / 1e6, s.passes_ns / 1e6, s.emission_ns / 1e6,
           s.link.prepare_ns / 1e6, s.link.host_compile_ns / 1e6, s.link.host_instantiate_ns / 1e6,
           s.link.object_bytes, s.link.module_bytes, (unsigned long long)s.code_bytes, s.direct_calls, s.image_calls, s.trampolines);
    return int32_t(last_status);
}

extern "C" __attribute__((visibility("default"))) const char *jitffi_symbol(void)
{
    return last.link.symbol;
}

// 0 inference, 1 IR, 2 passes, 3 emission, 4 prepare, 5 host compile, 6 instantiate (ns);
// 7 object bytes, 8 module bytes.
extern "C" __attribute__((visibility("default"))) int64_t jitffi_stat(int32_t which)
{
    const auto &s = last;
    switch (which) {
    case 0: return s.inference_ns;
    case 1: return s.ir_ns;
    case 2: return s.passes_ns;
    case 3: return s.emission_ns;
    case 4: return s.link.prepare_ns;
    case 5: return s.link.host_compile_ns;
    case 6: return s.link.host_instantiate_ns;
    case 7: return s.link.object_bytes;
    case 8: return s.link.module_bytes;
    }
    return -1;
}

// What runs a call of `signature` in the current world: 0 the interpreter, 1 image code,
// 2 code compiled at run time, 3 anything else (or nothing yet).
extern "C" __attribute__((visibility("default"))) int32_t jitffi_tier(void *signature)
{
    size_t world = jl_get_world_counter();
    jl_method_instance_t *mi = specialization(static_cast<jl_value_t *>(signature));
    jl_code_instance_t *ci = jl_method_compiled(mi, world);
    if (ci == nullptr) {
        for (ci = jl_atomic_load_relaxed(&mi->cache); ci; ci = jl_atomic_load_relaxed(&ci->next))
            if (jl_atomic_load_relaxed(&ci->min_world) <= world && world <= jl_atomic_load_relaxed(&ci->max_world) &&
                jl_atomic_load_relaxed(&ci->invoke) != nullptr)
                break;
        if (ci == nullptr)
            return 3;
    }
    if (jl_atomic_load_relaxed(&ci->invoke) == jl_fptr_interpret_call_addr)
        return 0;
    if (lookup(ci, world))
        return 2;
    if (jl_atomic_load_relaxed(&ci->flags) & JL_CI_FLAGS_FROM_IMAGE)
        return 1;
    return 3;
}

extern "C" __attribute__((visibility("default"))) int32_t jitffi_contains(const char *s, const char *part)
{
    return strstr(s, part) != nullptr;
}

extern "C" __attribute__((visibility("default"))) void jitffi_puts(const char *s)
{
    fputs(s, stdout);
}

extern "C" __attribute__((visibility("default"))) int64_t jitffi_yields(void)
{
    return jl_wasm_host_yield_count();
}

extern "C" int check_jit_ffi(int argc, char **argv)
{
    if (jl_typeinf_func == nullptr)
        fail("inference was not initialized");
    const char *mode = argc > 0 ? argv[0] : "ffi";
    printf("mode %s, world %zu\n", mode, jl_get_world_counter());
    jl_eval_string("Base.include(Main, \"/ffi/ffi.jl\")");
    if (jl_exception_occurred())
        fail("loading ffi.jl");
    std::string call = std::string("ffi_main(\"") + mode + "\", " + (argc > 1 ? argv[1] : "0") + ")";
    jl_value_t *result = jl_eval_string(call.c_str());
    if (!result || jl_exception_occurred())
        fail("the mode raised an error");
    if (!jl_is_bool(result) || result != jl_true)
        fail("the mode failed");
    printf("guest-jit-ffi: %s ok\n", mode);
    return 0;
}
