#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "jitlayers.h"
#include "aotcompile.h"
#include "julia_gcext.h"
#include "llvm-runtime-layout.h"
#include "wasm-jit.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Target/TargetMachine.h"

using namespace llvm;

extern "C" void jl_check_runtime_layout(uint64_t expected) JL_NOTSAFEPOINT;

namespace jl_wasm_jit {

namespace {
constexpr StringLiteral SpecName("jl_runtime_spec");
constexpr StringLiteral InvokeName("jl_runtime_invoke");

struct Installed {
    Entry entry;
    LinkedCode code;
    std::vector<void *> cells;
    jl_array_t *roots = nullptr;
    Installed *next = nullptr;
};

struct Job {
    Installed installed;
    SmallVector<char, 0> object;
    Symbols symbols;
    std::unique_ptr<TargetMachine> target;
    std::unique_ptr<LLVMContext> context;
    std::unique_ptr<Module> module;
    std::unique_ptr<jl_codegen_output_t> output;
    bool invoke = false;
};

Installed *installed;
bool compiling = false;

// Held from the capability probe until the entry is published or rolled back, so a host
// callback made during installation cannot start a second compilation.
struct Active {
    Active() JL_NOTSAFEPOINT { compiling = true; }
    ~Active() JL_NOTSAFEPOINT { compiling = false; }
};

bool valid_world(jl_code_instance_t *ci, size_t world) JL_NOTSAFEPOINT
{
    return jl_atomic_load_relaxed(&ci->min_world) <= world &&
           world <= jl_atomic_load_acquire(&ci->max_world);
}

Installed *find_code(jl_code_instance_t *ci, size_t world) JL_NOTSAFEPOINT
{
    if (!valid_world(ci, world))
        return nullptr;
    for (auto *code = installed; code; code = code->next)
        if (code->entry.ci == ci)
            return code;
    return nullptr;
}

void mark_installed(int) JL_NOTSAFEPOINT
{
    auto ptls = jl_current_task->ptls;
    for (auto *code = installed; code; code = code->next)
        jl_gc_mark_queue_obj(ptls, reinterpret_cast<jl_value_t *>(code->roots));
}

void initialize_backend()
{
    LLVMInitializeWebAssemblyTargetInfo();
    LLVMInitializeWebAssemblyTarget();
    LLVMInitializeWebAssemblyTargetMC();
    LLVMInitializeWebAssemblyAsmPrinter();
    const char *args[] = {"julia", "-wasm-enable-sjlj", "-wasm-use-legacy-eh=false"};
    jl_init_llvm_codegen_options(jl_options.debug_level, 128, args, nullptr);
}

std::unique_ptr<TargetMachine> target_machine()
{
    static const bool initialized = (initialize_backend(), true);
    (void)initialized;
    auto target = createAOTTargetMachine(jl_codegen_target_triple(), "generic",
                                        "+exception-handling,+tail-call", TargetOptions{}, 2);
    if (!target) {
        consumeError(target.takeError());
        return nullptr;
    }
    return std::move(*target);
}

void collect_symbols(Job &job, size_t world)
{
    const auto &out = *job.output;
    job.installed.cells.reserve(out.global_targets.size());
    for (auto [addr, global] : out.global_targets) {
        job.installed.cells.push_back(addr);
        job.symbols.entries.try_emplace(global->getName(),
            Symbol{reinterpret_cast<uintptr_t>(&job.installed.cells.back()), std::nullopt});
    }
    for (auto &[key, call] : out.call_targets) {
        auto [ci, api] = key;
        if (!call.decl->isDeclarationForLinker() || call.decl->use_empty())
            continue;
        auto *dependency = find_code(ci, world);
        if (!dependency || dependency->entry.api != api)
            continue;
        const auto &spec = dependency->code.entries.at(SpecName);
        job.symbols.entries.try_emplace(call.decl->getName(), spec);
    }
}

Status generate_ir(Job &job, jl_code_instance_t *ci, jl_code_info_t *src, size_t world)
{
    auto &out = *job.output;
    jl_cgparams_t params = jl_default_cgparams;
    params.gcstack_arg = 0;
    params.debug_info_level = 0;
    params.prefer_specsig = 1;
    out.params = &params;
    out.imaging_mode = false;
    auto funcs = jl_emit_codeinst(out, ci, src);
    if (!funcs || !funcs->specptr || !out.llvmcall_modules.empty() || !out.cfuncs.empty() ||
        !out.external_fns.empty() || !out.coverage_counters.empty())
        return Status::Unsupported;
    emit_always_inline(out, jl_get_method_ir);
    if (!out.llvmcall_modules.empty() || !out.cfuncs.empty())
        return Status::Unsupported;

    funcs->specptr->setName(SpecName);
    if (funcs->invoke) {
        funcs->invoke->setName(InvokeName);
        job.invoke = true;
    }
    job.installed.entry.api = funcs->invoke_api;
    jl_array_ptr_1d_push(out.temporary_roots, reinterpret_cast<jl_value_t *>(ci));
    collect_symbols(job, world);
    return Status::Ok;
}

Status emit(Job &job, jl_code_instance_t *ci, jl_code_info_t *src, size_t world, CompileStats &stats)
{
    const uint64_t start = jl_hrtime();
    job.target = target_machine();
    if (!job.target)
        return Status::Unsupported;
    job.context = std::make_unique<LLVMContext>();
    auto &triple = jl_codegen_target_triple();
    job.module = jl_create_llvm_module("runtime", *job.context,
                                    jl_create_datalayout(triple, job.target->createDataLayout()), triple);
    auto &module = *job.module;
    job.output = std::make_unique<jl_codegen_output_t>(module);
    auto &out = *job.output;
    out.temporary_roots = job.installed.roots = jl_alloc_array_1d(jl_array_any_type, 0);
    Status status = generate_ir(job, ci, src, world);
    if (status != Status::Ok)
        return status;
    if (verifyModule(module, &errs()) || module.getNamedGlobal("llvm.global_ctors"))
        return Status::BadObject;
    if (!valid_world(ci, world))
        return Status::World;
    auto optimizer_target = target_machine();
    if (!optimizer_target)
        return Status::Unsupported;
    jl_check_runtime_layout(getJuliaRuntimeLayoutFingerprint(module));
    const uint64_t ir_done = jl_hrtime();
    stats.ir_ns = ir_done - start;

    auto options = OptimizationOptions::defaults();
    options.runtime_emission = true;
    // Runtime emission uses the image pipeline's target ABI and engine-limit lowering.
    NewPM pipeline(std::move(optimizer_target), OptimizationLevel::O2, options);
    pipeline.run(module);
    module.setDataLayout(job.target->createDataLayout());
    if (verifyModule(module, &errs()))
        return Status::BadObject;
    const uint64_t passes_done = jl_hrtime();
    stats.passes_ns = passes_done - ir_done;

    raw_svector_ostream stream(job.object);
    legacy::PassManager emitter;
    addTargetPasses(&emitter, triple, job.target->getTargetIRAnalysis());
    if (job.target->addPassesToEmitFile(emitter, stream, nullptr, CodeGenFileType::ObjectFile, false))
        return Status::Unsupported;
    emitter.run(module);
    stats.emission_ns = jl_hrtime() - passes_done;
    return Status::Ok;
}

jl_code_info_t *compile_source(jl_code_instance_t *ci)
{
    jl_value_t *inferred = jl_atomic_load_acquire(&ci->inferred);
    if (!inferred)
        return nullptr;
    auto *mi = jl_get_ci_mi(ci);
    if (jl_is_string(inferred) && jl_is_method(mi->def.method)) {
        JL_GC_PUSH1(&inferred);
        inferred = reinterpret_cast<jl_value_t *>(jl_uncompress_ir(mi->def.method, ci, inferred));
        JL_GC_POP();
    }
    return jl_is_code_info(inferred) ? reinterpret_cast<jl_code_info_t *>(inferred) : nullptr;
}

Status infer_and_emit(Job &job, jl_method_instance_t *mi, size_t world, CompileStats &stats,
                      Entry &entry)
{
    jl_code_instance_t *ci = nullptr;
    jl_code_info_t *src = nullptr;
    JL_GC_PUSH2(&ci, &src);
    const uint64_t start = jl_hrtime();
    ci = jl_type_infer(mi, world, SOURCE_MODE_ABI, jl_options.trim);
    if (ci && valid_world(ci, world)) {
        if (auto *previous = find_code(ci, world)) {
            entry = previous->entry;
            JL_GC_POP();
            return Status::Ok;
        }
        src = compile_source(ci);
    }
    stats.inference_ns = jl_hrtime() - start;
    Status status = Status::NoIR;
    if (src) {
        job.installed.entry.ci = ci;
        status = emit(job, ci, src, world, stats);
    }
    else if (ci && !valid_world(ci, world)) {
        status = Status::World;
    }
    JL_GC_POP();
    return status;
}
}

const Entry *lookup(jl_code_instance_t *ci, size_t world)
{
    if (auto *code = find_code(ci, world))
        return &code->entry;
    return nullptr;
}

extern "C" Status jl_wasm_compile_method(jl_method_instance_t *mi, size_t world,
                                         Entry *entry, CompileStats *stats)
{
    *entry = {};
    *stats = {};
    if (world == 0 || world > jl_get_world_counter())
        return Status::World;
    if (compiling)
        return Status::Busy;
    Active active;
    Status status = host_available();
    if (status != Status::Ok)
        return status;
    static const bool root_scanner = (jl_gc_set_cb_root_scanner(mark_installed, 1), true);
    (void)root_scanner;

    auto job = std::make_unique<Job>();
    auto code = std::make_unique<Installed>();
    JL_GC_PUSH1(&job->installed.roots);
    JL_TRY {
        status = infer_and_emit(*job, mi, world, *stats, *entry);
    }
    JL_CATCH {
        status = Status::Unsupported;
    }
    if (status != Status::Ok || entry->ci) {
        JL_GC_POP();
        return status;
    }
    const StringRef names[] = {SpecName, InvokeName};
    auto &pending = job->installed;
    status = link(job->object, job->symbols, ArrayRef(names).take_front(job->invoke ? 2 : 1),
                  pending.code, stats->link, [&] { return valid_world(pending.entry.ci, world); });
    JL_GC_POP();
    if (status != Status::Ok)
        return status;

    *code = std::move(pending);
    code->entry.specptr = code->code.entries.at(SpecName).address;
    if (job->invoke)
        code->entry.invoke = code->code.entries.at(InvokeName).address;
    code->next = installed;
    installed = code.release();
    *entry = installed->entry;
    return Status::Ok;
}

}

#endif
