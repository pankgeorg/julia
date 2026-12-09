#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "jitlayers.h"
#include "aotcompile.h"
#include "julia_gcext.h"
#include "llvm-runtime-layout.h"
#include "passes.h"
#include "wasm-jit.h"
#include "wasm-limits.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/Support/ErrorHandling.h"
#include <new>
#include "llvm/IR/Verifier.h"
#include "llvm/Object/Wasm.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Target/TargetMachine.h"

#include <cstdlib>
#include <optional>
#include <string>

using namespace llvm;

extern "C" void jl_check_runtime_layout(uint64_t expected) JL_NOTSAFEPOINT;
extern "C" JL_DLLEXPORT const char *jl_wasm_allocation_failure_fatal;
extern "C" JL_DLLEXPORT uint32_t jl_wasm_interrupts_forced;
extern "C" JL_DLLEXPORT void jl_wasm_register_engine_step(size_t step, size_t step_out) JL_NOTSAFEPOINT;

namespace jl_wasm_jit {

namespace {
constexpr StringLiteral SpecName("jl_runtime_spec");
constexpr StringLiteral InvokeName("jl_runtime_invoke");
constexpr StringLiteral TargetCPU("generic");
constexpr StringLiteral TargetFeatures("+exception-handling,+tail-call");
// The stack, above the task's limit, that a request must have left when it starts to
// generate code. Inference meters its stack as compiled code does; code generation, the
// pipeline and emission do not: they take up to 45 KiB of linear stack for the largest
// test functions at wasm32 and 64 KiB at wasm64, and engine stack within what that
// headroom and the reserve below the limit leave (julia_internal.h).
constexpr size_t EmitHeadroom = 128 * 1024;

// An installed object. Its table slots, data and roots are kept for the life of
// the process: a frame or a paused task of an older world may still run its code
// after its CodeInstance stops being valid, and nothing tracks when none can.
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
    WasmEngineSteps steps;
    // The callees called directly, which must stay valid in the compile world until the
    // entry is published: a direct call has no world check when it is made.
    SmallVector<jl_code_instance_t *, 4> bound;
    bool invoke = false;
};

Installed *installed;
bool compiling = false;

// Held from the capability probe until the entry is published or rolled back, so a host
// callback made during installation cannot start a second compilation. Nothing raises a
// Julia exception while it is held, other than inside JL_TRY.
struct Active {
    Active() JL_NOTSAFEPOINT { compiling = true; }
    ~Active() JL_NOTSAFEPOINT { compiling = false; }
};

// The memory a request must be able to allocate when it starts to generate code, or it
// leaves the method to the interpreter. Code generation, the pipeline and emission of the
// largest test function that was measured took less than 3.7 MiB at either width.
constexpr size_t MemoryHeadroom = 8 * 1024 * 1024;

// A failed allocation of C++ or LLVM ends the process: LLVM's state is not built to be
// unwound, and a request that could fail in it is refused before it starts.
[[noreturn]] void out_of_memory(const char *prefix, const char *reason)
{
    jl_safe_printf("fatal: %s: out of memory during WASI runtime compilation\n%s\n", prefix, reason);
    abort();
}

// While generating code, an OutOfMemoryError ends the process too (task.c).
struct FatalAllocation {
    explicit FatalAllocation(const char *work) JL_NOTSAFEPOINT { jl_wasm_allocation_failure_fatal = work; }
    ~FatalAllocation() JL_NOTSAFEPOINT { jl_wasm_allocation_failure_fatal = nullptr; }
};

bool memory_available() JL_NOTSAFEPOINT
{
    void *volatile probe = malloc(MemoryHeadroom);
    if (probe == nullptr)
        return false;
    free(probe);
    return true;
}

void llvm_out_of_memory(void *, const char *reason, bool)
{
    out_of_memory("LLVM ERROR", reason);
}


bool valid_world(jl_code_instance_t *ci, size_t world) JL_NOTSAFEPOINT
{
    return jl_atomic_load_relaxed(&ci->min_world) <= world &&
           world <= jl_atomic_load_acquire(&ci->max_world);
}

Installed *find_installed(jl_code_instance_t *ci) JL_NOTSAFEPOINT
{
    for (auto *code = installed; code; code = code->next)
        if (code->entry.ci == ci)
            return code;
    return nullptr;
}

Installed *find_code(jl_code_instance_t *ci, size_t world) JL_NOTSAFEPOINT
{
    return valid_world(ci, world) ? find_installed(ci) : nullptr;
}

void mark_installed(int) JL_NOTSAFEPOINT
{
    auto ptls = jl_current_task->ptls;
    for (auto *code = installed; code; code = code->next)
        jl_gc_mark_queue_obj(ptls, reinterpret_cast<jl_value_t *>(code->roots));
}

// The code a CodeInstance already runs, if any: its published entry, whoever
// compiled it (this compiler or the image). The interpreter is not code.
bool published_entry(jl_code_instance_t *ci, Entry &entry) JL_NOTSAFEPOINT
{
    uint8_t flags;
    jl_callptr_t invoke;
    void *specptr;
    jl_read_codeinst_invoke(ci, &flags, &invoke, &specptr, 0);
    if (invoke == nullptr || invoke == jl_fptr_interpret_call_addr || invoke == jl_fptr_wait_for_compiled_addr)
        return false;
    entry.ci = ci;
    entry.specptr = reinterpret_cast<uintptr_t>(specptr);
    entry.api = jl_callptr_invoke_api(invoke);
    entry.invoke = entry.api == JL_INVOKE_SPECSIG ? reinterpret_cast<uintptr_t>(invoke) : 0;
    return true;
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
    auto target = createAOTTargetMachine(jl_codegen_target_triple(), TargetCPU, TargetFeatures,
                                        TargetOptions{}, 2);
    if (!target) {
        consumeError(target.takeError());
        return nullptr;
    }
    return std::move(*target);
}

// The entry a direct call to `ci` with `api` can take in `world`: code this compiler
// installed, or a specialized entry the image published. An image entry's type is checked
// by the engine when the module is instantiated.
std::optional<Symbol> callee_symbol(jl_code_instance_t *ci, jl_invoke_api_t api, size_t world,
                                    CompileStats &stats) JL_NOTSAFEPOINT
{
    if (!valid_world(ci, world))
        return std::nullopt;
    if (auto *dependency = find_installed(ci)) {
        if (dependency->entry.api != api)
            return std::nullopt;
        ++stats.direct_calls;
        return dependency->code.entries.at(SpecName);
    }
    Entry entry;
    if (!published_entry(ci, entry) || !entry.specptr)
        return std::nullopt;
    if (entry.api != api || (api != JL_INVOKE_SPECSIG && api != JL_INVOKE_ARGS))
        return std::nullopt;
    ++stats.image_calls;
    return Symbol{entry.specptr, std::nullopt, true};
}

// As the image emitter's call-target linking: a callee without code of the call's ABI is
// reached through jl_invoke, which runs whatever code its MethodInstance has in the
// caller's world when the call is made, compiled later or interpreted.
void link_call_targets(Job &job, size_t world, CompileStats &stats)
{
    auto &out = *job.output;
    for (auto &[key, call] : out.call_targets) {
        auto [ci, api] = key;
        if (!call.decl->isDeclarationForLinker() || call.decl->use_empty())
            continue;
        if (auto symbol = callee_symbol(ci, jl_invoke_api_t(api), world, stats)) {
            job.symbols.entries.try_emplace(call.decl->getName(), *symbol);
            job.bound.push_back(ci);
            continue;
        }
        ++stats.trampolines;
        Function *f = emit_tojlinvoke(ci, StringRef(), out);
        f->setLinkage(GlobalValue::InternalLinkage);
        if (api == JL_INVOKE_SPECSIG)
            f = emit_specsig_to_fptr1(out, ci, f);
        call.decl->replaceAllUsesWith(f);
        call.decl->eraseFromParent();
        call.decl = f;
    }
}

void collect_cells(Job &job)
{
    const auto &out = *job.output;
    job.installed.cells.reserve(out.global_targets.size());
    for (auto [addr, global] : out.global_targets) {
        job.installed.cells.push_back(addr);
        job.symbols.entries.try_emplace(global->getName(),
            Symbol{reinterpret_cast<uintptr_t>(&job.installed.cells.back()), std::nullopt});
    }
}

Status generate_ir(Job &job, jl_code_instance_t *ci, jl_code_info_t *src, size_t world, CompileStats &stats)
{
    auto &out = *job.output;
    jl_cgparams_t params = jl_default_cgparams;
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
    link_call_targets(job, world, stats);
    collect_cells(job);
    out.params = &jl_default_cgparams;
    return Status::Ok;
}

void count_locals(ArrayRef<char> object, CompileStats &stats)
{
    auto bin = object::ObjectFile::createObjectFile(MemoryBufferRef(StringRef(object.data(), object.size()), "runtime object"));
    if (!bin) {
        consumeError(bin.takeError());
        return;
    }
    auto *wobj = dyn_cast<object::WasmObjectFile>(bin->get());
    if (!wobj)
        return;
    for (const auto &fn : wobj->functions()) {
        uint64_t locals = wobj->types()[fn.SigIndex].Params.size();
        for (const auto &l : fn.Locals)
            locals += l.Count;
        stats.max_locals = std::max(stats.max_locals, locals);
    }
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
    Status status = generate_ir(job, ci, src, world, stats);
    if (status != Status::Ok)
        return status;
    // The backend takes the target of each function from its attributes, as the image
    // emitter sets them: setjmp, which a try lowers to, needs exception handling there.
    const JuliaWasmTargetProfile profile{TargetCPU.str(), TargetFeatures.str()};
    applyJuliaWasmTargetProfile(module, profile);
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

    // The image emitter's order (aotcompile.cpp, add_output_impl): optimize with Julia's
    // layout, restore the backend's, bound the locals, then size the frame records from
    // the emitted object.
    auto options = OptimizationOptions::defaults();
    options.runtime_emission = true;
    NewPM pipeline(std::move(optimizer_target), OptimizationLevel::O2, options);
    pipeline.run(module);
    module.setDataLayout(job.target->createDataLayout());
    for (Function &F : module) {
        if (F.isDeclaration())
            continue;
        uint64_t values = 0;
        for (Argument &A : F.args())
            values += jl_wasm_lowered_values(A.getType(), false);
        for (Instruction &I : instructions(F))
            values += jl_wasm_lowered_values(I.getType(), false);
        stats.max_values = std::max(stats.max_values, values);
        auto volatile_loads = [&F] {
            uint64_t n = 0;
            for (Instruction &I : instructions(F))
                if (auto *load = dyn_cast<LoadInst>(&I))
                    n += load->isVolatile();
            return n;
        };
        uint64_t before = volatile_loads();
        jl_wasm_bound_locals(F);
        stats.demoted_loads += volatile_loads() - before;
    }
    applyJuliaWasmTargetProfile(module, profile); // and on the functions the pipeline added
    if (verifyModule(module, &errs()))
        return Status::BadObject;
    const uint64_t passes_done = jl_hrtime();
    stats.passes_ns = passes_done - ir_done;

    bool unsupported = false;
    auto error = size_wasm_frames(module, job.object, [&](Module &M, SmallVectorImpl<char> &buf) {
        const uint64_t round_start = jl_hrtime();
        raw_svector_ostream stream(buf);
        legacy::PassManager emitter;
        addTargetPasses(&emitter, triple, job.target->getTargetIRAnalysis());
        if (job.target->addPassesToEmitFile(emitter, stream, nullptr, CodeGenFileType::ObjectFile, false))
            unsupported = true;
        else
            emitter.run(M);
        if (stats.first_emission_ns == 0)
            stats.first_emission_ns = jl_hrtime() - round_start;
        return Error::success();
    }, &job.steps);
    if (error) {
        consumeError(std::move(error));
        return Status::BadObject;
    }
    if (unsupported)
        return Status::Unsupported;
    stats.emission_ns = jl_hrtime() - passes_done;
    stats.emission_rounds = job.steps.rounds;
    stats.engine_step = job.steps.step;
    stats.engine_step_out = job.steps.step_out;
    count_locals(job.object, stats);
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
        if (published_entry(ci, entry)) {
            JL_GC_POP();
            return Status::Ok;
        }
        src = compile_source(ci);
    }
    stats.inference_ns = jl_hrtime() - start;
    Status status = Status::NoIR;
    const uintptr_t sp = reinterpret_cast<uintptr_t>(__stack_pointer);
    const uintptr_t limit = reinterpret_cast<uintptr_t>(jl_wasm_stack_limit);
    if (src && limit != 0 && (sp < limit || sp - limit < EmitHeadroom)) {
        status = Status::Stack;
    }
    else if (src && !memory_available()) {
        status = Status::OutOfMemory;
    }
    else if (src) {
        job.installed.entry.ci = ci;
        FatalAllocation fatal("WASI runtime code generation");
        status = emit(job, ci, src, world, stats);
    }
    else if (ci && !valid_world(ci, world)) {
        status = Status::World;
    }
    JL_GC_POP();
    return status;
}

// Publication, as the native JIT's (jitlayers.cpp, jl_publish_compiled_ci): whoever
// sets specptr from null owns the CodeInstance's entry; the specialized flag is set
// before invoke is released, and invoke matching specptr is flagged last, so a reader
// that sees both pointers (jl_read_codeinst_invoke) sees a complete entry.
void publish(jl_code_instance_t *ci, const Entry &entry) JL_NOTSAFEPOINT
{
    void *prev = nullptr;
    void *spec = reinterpret_cast<void *>(entry.specptr);
    jl_callptr_t invoke = entry.api == JL_INVOKE_SPECSIG ? reinterpret_cast<jl_callptr_t>(entry.invoke)
                                                         : jl_invoke_api_callptr(entry.api);
    bool owner = jl_atomic_cmpswap_acqrel(&ci->specptr.fptr, &prev, spec);
    assert(owner && "publication was checked before installation was kept");
    (void)owner;
    if (entry.api == JL_INVOKE_SPECSIG)
        jl_atomic_fetch_or_relaxed(&ci->flags, JL_CI_FLAGS_SPECPTR_SPECIALIZED);
    jl_atomic_store_release(&ci->invoke, invoke);
    jl_atomic_fetch_or_relaxed(&ci->flags, JL_CI_FLAGS_INVOKE_MATCHES_SPECPTR);
}

// After publication, the dispatch state that would still choose other code for the
// CodeInstance's signature in its worlds: cache entries that send it to the method's
// template, which are ended as adding code to the native JIT ends them
// (jl_add_codeinsts_to_jit), and interpreter entries of the same MethodInstance cached
// ahead of it, which are made invalid from its first world on. An interpreter entry
// runs the same method; ending it early changes nothing an older world sees.
void end_shadowing(jl_code_instance_t *ci)
{
    jl_method_instance_t *mi = jl_get_ci_mi(ci);
    if (!jl_is_method(mi->def.method))
        return;
    size_t min_world = jl_atomic_load_relaxed(&ci->min_world);
    JL_LOCK(&world_counter_lock);
    for (auto *other = jl_atomic_load_relaxed(&mi->cache); other && other != ci;
         other = jl_atomic_load_relaxed(&other->next)) {
        if (other->owner != jl_nothing || jl_atomic_load_relaxed(&other->invoke) != jl_fptr_interpret_call_addr ||
            jl_atomic_load_relaxed(&other->inferred) != jl_nothing)
            continue;
        size_t other_min = jl_atomic_load_relaxed(&other->min_world);
        size_t end = min_world > other_min ? min_world - 1 : other_min - 1;
        if (jl_atomic_load_relaxed(&other->max_world) > end)
            jl_atomic_store_release(&other->max_world, end);
    }
    JL_UNLOCK(&world_counter_lock);
    jl_method_instance_t *unspec = jl_atomic_load_relaxed(&mi->def.method->unspecialized);
    if (unspec == nullptr || unspec == mi)
        return;
    jl_array_t *pairs = jl_alloc_vec_any(2);
    JL_GC_PUSH1(&pairs);
    jl_array_ptr_set(pairs, 0, reinterpret_cast<jl_value_t *>(unspec));
    jl_array_ptr_set(pairs, 1, mi->specTypes);
    jl_method_table_invalidate_deferred(pairs, 0);
    JL_GC_POP();
}

// JULIA_WASM_COMPILE_ALL: "1" for every method, or the name of the one module whose
// methods are compiled on their first call.
// The value is read once, on the first eligible call.
bool compile_on_first_call(jl_method_t *m)
{
    static const std::string value = [] {
        const char *v = getenv("JULIA_WASM_COMPILE_ALL");
        return std::string(v ? v : "");
    }();
    if (value.empty())
        return false;
    return value == "1" || value == jl_symbol_name(m->module->name);
}
}

const Entry *lookup(jl_code_instance_t *ci, size_t world)
{
    if (auto *code = find_code(ci, world))
        return &code->entry;
    return nullptr;
}

namespace {
// Compiles and publishes. An error raised after publication is returned in `error`, to be
// raised once the compiler and this request's state are released.
Status compile_and_publish(jl_method_instance_t *mi, size_t world, Entry *entry, CompileStats *stats,
                           jl_value_t **error)
{
    if (compiling)
        return Status::Busy;
    Active active;
    Status status = host_available();
    if (status != Status::Ok)
        return status;
    static const bool handlers = (jl_gc_set_cb_root_scanner(mark_installed, 1), remove_bad_alloc_error_handler(),
                                  install_bad_alloc_error_handler(llvm_out_of_memory), true);
    (void)handlers;

    auto job = std::make_unique<Job>();
    auto code = std::make_unique<Installed>();
    bool thrown = false;
    JL_GC_PUSH1(&job->installed.roots);
    JL_TRY {
        status = infer_and_emit(*job, mi, world, *stats, *entry);
    }
    JL_CATCH {
        thrown = true;
        jl_wasm_allocation_failure_fatal = nullptr;
        jl_value_t *e = jl_current_exception(jl_current_task);
        status = e == jl_memory_exception ? Status::OutOfMemory : Status::Unsupported;
        // An interrupt forced through the deferral fails the request and is raised after it.
        if (e == jl_interrupt_exception)
            *error = e;
    }
    // A throw left LLVM objects in a state their destructors cannot rely on: they are
    // abandoned.
    if (thrown) {
        (void)job->context.release();
        (void)job->module.release();
        (void)job->output.release();
        (void)job->target.release();
    }
    if (status != Status::Ok || entry->ci) {
        JL_GC_POP();
        return status;
    }
    const StringRef names[] = {SpecName, InvokeName};
    auto &pending = job->installed;
    jl_code_instance_t *ci = pending.entry.ci;
    // The CodeInstance and the callees it calls directly must still be valid in the compile
    // world, and it must have no entry: a CodeInstance invalidated while this ran keeps its
    // validity up to the world it was invalidated in, so the code is published for those
    // worlds only. Linking parses and copies the object, and installation reserves slots
    // and keeps the host's reply: an allocation failure in either ends the process, as one
    // while generating code does.
    std::optional<FatalAllocation> fatal(std::in_place, "WASI runtime linking and installation");
    status = link(job->object, job->symbols, ArrayRef(names).take_front(job->invoke ? 2 : 1),
                  pending.code, stats->link, [&] {
                      for (auto *callee : job->bound)
                          if (!valid_world(callee, world))
                              return false;
                      return valid_world(ci, world) && jl_atomic_load_acquire(&ci->specptr.fptr) == nullptr;
                  });
    if (status != Status::Ok) {
        JL_GC_POP();
        return status;
    }

    // Nothing from the installed host reply to the published entry can run Julia code or
    // collect: the object's roots, steps and slots are owned before its entry is visible.
    *code = std::move(pending);
    code->entry.specptr = code->code.entries.at(SpecName).address;
    if (job->invoke)
        code->entry.invoke = code->code.entries.at(InvokeName).address;
    code->next = installed;
    installed = code.release();
    jl_wasm_register_engine_step(job->steps.step, job->steps.step_out);
    // A task's limit is set from the reserve when it starts or is switched to; the
    // running task enters the new code with the reserve that includes it.
    jl_task_t *ct = jl_current_task;
    jl_set_stack_limit(ct->ptls, ct);
    publish(ci, installed->entry);
    *entry = installed->entry;
    fatal.reset();
    JL_GC_POP();
    {
        JL_TRY {
            end_shadowing(ci);
        }
        JL_CATCH {
            *error = jl_current_exception(jl_current_task);
        }
    }
    return Status::Ok;
}
}

extern "C" Status jl_wasm_compile_method(jl_method_instance_t *mi, size_t world,
                                         Entry *entry, CompileStats *stats)
{
    *entry = {};
    *stats = {};
    if (world == 0 || world > jl_get_world_counter())
        return Status::World;
    jl_value_t *error = nullptr;
    JL_GC_PUSH1(&error);
    // An interrupt is deferred while the compiler is held and taken once it is released,
    // after publication or rollback; an error raised there comes first, and the interrupt
    // stays pending for the next poll. One forced through the deferral is raised then too.
    JL_SIGATOMIC_BEGIN();
    const uint32_t forced = jl_wasm_interrupts_forced;
    Status status = compile_and_publish(mi, world, entry, stats, &error);
    // An interrupt forced through the deferral may have been caught by inference's handler,
    // which fails inference instead of rethrowing: it is raised here.
    if (!error && jl_wasm_interrupts_forced != forced)
        error = jl_interrupt_exception;
    if (error) {
        jl_current_task->ptls->defer_signal--;
        jl_throw(error);
    }
    JL_GC_POP();
    JL_SIGATOMIC_END();
    return status;
}

}

// With JULIA_WASM_COMPILE_ALL set, a CodeInstance that dispatch would otherwise leave to
// the interpreter is compiled when it is first called (with --compile=yes), for testing.
// Otherwise, as without a compiler, nothing is compiled here.
extern "C" JL_DLLEXPORT_CODEGEN int jl_compile_codeinst_impl(jl_code_instance_t *ci)
{
    if (jl_wasm_jit::compiling || ci->owner != jl_nothing || jl_is_compiled_codeinst(ci))
        return 0;
    jl_method_instance_t *mi = jl_get_ci_mi(ci);
    if (!jl_is_method(mi->def.method) || !jl_wasm_jit::compile_on_first_call(mi->def.method))
        return 0;
    size_t world = jl_atomic_load_relaxed(&ci->max_world);
    size_t current = jl_get_world_counter();
    if (world > current)
        world = current;
    jl_wasm_jit::Entry entry;
    jl_wasm_jit::CompileStats stats;
    JL_GC_PUSH1(&ci);
    auto status = jl_wasm_jit::jl_wasm_compile_method(mi, world, &entry, &stats);
    JL_GC_POP();
    return status == jl_wasm_jit::Status::Ok && jl_is_compiled_codeinst(ci);
}

// C++ allocation in a build with the run-time compiler: as libc++'s, except that a failure
// ends the process with a message (out_of_memory) rather than raising std::bad_alloc, which
// nothing catches. The nothrow forms return null. libc++'s operator delete frees all of them.
namespace {
void *checked_allocation(void *p)
{
    if (p == nullptr)
        jl_wasm_jit::out_of_memory("C++", "an allocation failed");
    return p;
}

void *aligned_allocation(size_t size, std::align_val_t alignment) noexcept
{
    size_t align = static_cast<size_t>(alignment);
    if (align < sizeof(void *))
        align = sizeof(void *);
    void *p = nullptr;
    return posix_memalign(&p, align, size ? size : 1) == 0 ? p : nullptr;
}
}

void *operator new(size_t size)
{
    return checked_allocation(malloc(size ? size : 1));
}
void *operator new[](size_t size)
{
    return checked_allocation(malloc(size ? size : 1));
}
void *operator new(size_t size, std::align_val_t alignment)
{
    return checked_allocation(aligned_allocation(size, alignment));
}
void *operator new[](size_t size, std::align_val_t alignment)
{
    return checked_allocation(aligned_allocation(size, alignment));
}
void *operator new(size_t size, const std::nothrow_t &) noexcept
{
    return malloc(size ? size : 1);
}
void *operator new[](size_t size, const std::nothrow_t &) noexcept
{
    return malloc(size ? size : 1);
}
void *operator new(size_t size, std::align_val_t alignment, const std::nothrow_t &) noexcept
{
    return aligned_allocation(size, alignment);
}
void *operator new[](size_t size, std::align_val_t alignment, const std::nothrow_t &) noexcept
{
    return aligned_allocation(size, alignment);
}

#endif
