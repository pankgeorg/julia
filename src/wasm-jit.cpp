#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "jitlayers.h"
#include "aotcompile.h"
#include "julia_gcext.h"
#include "llvm-runtime-layout.h"
#include "passes.h"
#include "wasm-jit.h"
#include "wasm-pkgimage-emit.h"
#include "wasm-jit-tier.h"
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
extern "C" char __stack_low[], __data_end[];

// The stack that code generation, linking and installation run on: the lowest part of the
// linear stack, which the root task's leaves out (init.c). Inference runs on the task's own
// stack and meters it as compiled code does; this part is not metered. The linker places the
// linear stack before all data, at address 0, so a frame that overruns this one leaves
// linear memory and traps (on wasm32, while the memory is below 4 GiB). Requests made for
// the test functions took at most 64 KiB of it.
extern "C" JL_DLLEXPORT const size_t jl_wasm_compiler_stack_size = 512 * 1024;

// Runs `fn` on the compiler's stack, with the stack limit of compiled code at its reserve. A
// throw out of `fn` leaves the stack pointer to the handler; the handler resets the limit
// (jl_set_stack_limit).
extern "C" JL_DLLEXPORT NOINLINE void jl_wasm_on_compiler_stack(void (*fn)(void *), void *arg)
{
    jl_ptls_t ptls = jl_current_task->ptls;
    char *lo = __stack_low + 16;
    char *limit = ptls->stack_limit;
    void *sp = __stack_pointer;
    ptls->stack_limit = jl_wasm_stack_limit = lo + JL_STACK_LIMIT_RESERVE;
    __stack_pointer = lo + jl_wasm_compiler_stack_size;
    fn(arg);
    __stack_pointer = sp;
    ptls->stack_limit = jl_wasm_stack_limit = limit;
}
extern "C" JL_DLLEXPORT void jl_wasm_register_engine_step(size_t step, size_t step_out) JL_NOTSAFEPOINT;

// The compiler-rt functions the backend calls for 128-bit integer operations, which
// code compiled here calls where the module defines them.
extern "C" {
__int128 __multi3(__int128, __int128);
__int128 __divti3(__int128, __int128);
__int128 __modti3(__int128, __int128);
unsigned __int128 __udivti3(unsigned __int128, unsigned __int128);
unsigned __int128 __umodti3(unsigned __int128, unsigned __int128);
__int128 __ashlti3(__int128, int);
__int128 __ashrti3(__int128, int);
__int128 __lshrti3(__int128, int);
__int128 __muloti4(__int128, __int128, int *);
__int128 __fixdfti(double);
__int128 __fixsfti(float);
unsigned __int128 __fixunsdfti(double);
unsigned __int128 __fixunssfti(float);
double __floattidf(__int128);
float __floattisf(__int128);
double __floatuntidf(unsigned __int128);
float __floatuntisf(unsigned __int128);
}

namespace jl_wasm_jit {

namespace {
constexpr StringLiteral SpecName("jl_runtime_spec");
constexpr StringLiteral InvokeName("jl_runtime_invoke");
constexpr StringLiteral TargetCPU("generic");
constexpr StringLiteral TargetFeatures("+exception-handling,+tail-call");

// The linear stack is below all data only if the linker placed it first.
bool compiler_stack_contained() JL_NOTSAFEPOINT
{
    return reinterpret_cast<uintptr_t>(__stack_low) < reinterpret_cast<uintptr_t>(__data_end);
}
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
    Capture *capture = nullptr;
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
    const char *work = jl_wasm_allocation_failure_fatal ? jl_wasm_allocation_failure_fatal : "WASI runtime compilation";
    jl_safe_printf("fatal: %s: out of memory during %s\n%s\n", prefix, work, reason);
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
    // WebAssembly FastISel selects scalar compares for vector icmp/fcmp operands. LLVM selects
    // with FastISel at -O0, and for optnone functions at every level, unless this option
    // disables it; the target machine's own flag is overwritten when the passes are added.
    const char *args[] = {"julia", "-wasm-enable-sjlj", "-wasm-use-legacy-eh=false",
                          "-fast-isel=false"};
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

// The library functions the backend calls by name (compiler-rt's, and the half-precision
// conversions, which are the runtime's as in the image: aotcompile.cpp, injectCRTAlias).
// The engine checks each one's type against the import when the module is instantiated.
void bind_builtins(Job &job)
{
    static const std::pair<const char *, uintptr_t> builtins[] = {
        {"__multi3", reinterpret_cast<uintptr_t>(&__multi3)},
        {"__divti3", reinterpret_cast<uintptr_t>(&__divti3)},
        {"__modti3", reinterpret_cast<uintptr_t>(&__modti3)},
        {"__udivti3", reinterpret_cast<uintptr_t>(&__udivti3)},
        {"__umodti3", reinterpret_cast<uintptr_t>(&__umodti3)},
        {"__ashlti3", reinterpret_cast<uintptr_t>(&__ashlti3)},
        {"__ashrti3", reinterpret_cast<uintptr_t>(&__ashrti3)},
        {"__lshrti3", reinterpret_cast<uintptr_t>(&__lshrti3)},
        {"__muloti4", reinterpret_cast<uintptr_t>(&__muloti4)},
        {"__fixdfti", reinterpret_cast<uintptr_t>(&__fixdfti)},
        {"__fixsfti", reinterpret_cast<uintptr_t>(&__fixsfti)},
        {"__fixunsdfti", reinterpret_cast<uintptr_t>(&__fixunsdfti)},
        {"__fixunssfti", reinterpret_cast<uintptr_t>(&__fixunssfti)},
        {"__floattidf", reinterpret_cast<uintptr_t>(&__floattidf)},
        {"__floattisf", reinterpret_cast<uintptr_t>(&__floattisf)},
        {"__floatuntidf", reinterpret_cast<uintptr_t>(&__floatuntidf)},
        {"__floatuntisf", reinterpret_cast<uintptr_t>(&__floatuntisf)},
        {"__gnu_h2f_ieee", reinterpret_cast<uintptr_t>(&julia_half_to_float)},
        {"__extendhfsf2", reinterpret_cast<uintptr_t>(&julia_half_to_float)},
        {"__gnu_f2h_ieee", reinterpret_cast<uintptr_t>(&julia_float_to_half)},
        {"__truncsfhf2", reinterpret_cast<uintptr_t>(&julia_float_to_half)},
        {"__truncdfhf2", reinterpret_cast<uintptr_t>(&julia_double_to_half)},
    };
    for (auto [name, address] : builtins)
        job.symbols.entries.try_emplace(name, Symbol{address, std::nullopt, true});
}

// A @cfunction's data starts with the wrapper's fallback, an adapter that calls the
// function by dynamic dispatch, as the image's do when they have no code for it
// (aotcompile.cpp, generate_cfunc_thunks): the wrapper runs it in the world of each call
// (runtime_ccall.c, jl_get_abi_converter).
void bind_cfunctions(jl_codegen_output_t &out)
{
    for (cfunc_decl_t &cfunc : out.cfuncs) {
        Function *unspec = out.get_module().getFunction(emit_abi_dispatcher(out, cfunc.abi, nullptr, nullptr));
        auto *init = cast<ConstantArray>(cfunc.cfuncdata->getInitializer());
        SmallVector<Constant *, 8> values;
        for (unsigned i = 0; i < init->getNumOperands(); ++i)
            values.push_back(init->getOperand(i));
        assert(values.size() == 8 && values[0]->isNullValue() && values[4]->isNullValue());
        values[0] = unspec;
        values[4] = unspec;
        cfunc.cfuncdata->setInitializer(ConstantArray::get(init->getType(), values));
    }
    out.cfuncs.clear();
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

// Reject absolute pointers before optimization can fold them into integers.
// The package source subset cannot synthesize pointer literals or inline IR.
bool relocatable(Module &module)
{
    if (!module.getModuleInlineAsm().empty() || !module.alias_empty() || !module.ifunc_empty())
        return false;
    auto allowed = [](Constant *value, auto &self) -> bool {
        if (isa<GlobalValue>(value))
            return true;
        if (isa<BlockAddress>(value) || isa<ConstantExpr>(value))
            return false;
        for (auto &operand : value->operands())
            if (!self(cast<Constant>(operand.get()), self))
                return false;
        return true;
    };
    for (GlobalVariable &g : module.globals())
        if (g.isThreadLocal() || (g.hasInitializer() && !allowed(g.getInitializer(), allowed)))
            return false;
    for (Function &f : module) {
        for (Instruction &inst : instructions(f)) {
            if (isa<IntToPtrInst>(inst) || isa<PtrToIntInst>(inst))
                return false;
            for (auto &operand : inst.operands()) {
                if (isa<InlineAsm>(operand))
                    return false;
                if (auto *c = dyn_cast<Constant>(operand))
                    if (!allowed(c, allowed))
                        return false;
            }
        }
    }
    return true;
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
    if (!funcs || !funcs->specptr || !out.external_fns.empty() || !out.coverage_counters.empty())
        return Status::Unsupported;
    if (job.capture) {
        if (!out.call_targets.empty()) {
            job.capture->reason = "EDGE";
            return Status::Unsupported;
        }
        if (!out.cfuncs.empty() || !out.llvmcall_modules.empty() || !out.libMapGV.empty() ||
            !out.symMapDefault.empty() || !out.allPltMap.empty() || !out.image_coverage_counters.empty())
            return Status::Unsupported;
        if (!funcs->invoke || funcs->invoke_api != JL_INVOKE_SPECSIG)
            return Status::Signature;
        if (out.global_targets.size() != 1 || out.global_targets.begin()->first != ci ||
            !relocatable(*job.module)) {
            job.capture->reason = "ROOT";
            return Status::Unsupported;
        }
        job.capture->recipe.frame = out.global_targets.begin()->second->getName().str();
    }
    else {
        emit_always_inline(out, jl_get_method_ir);
        emit_llvmcall_modules(out);
        out.llvmcall_modules.clear();
        bind_cfunctions(out);
        bind_builtins(job);
    }

    funcs->specptr->setName(SpecName);
    if (funcs->invoke) {
        funcs->invoke->setName(InvokeName);
        job.invoke = true;
    }
    job.installed.entry.api = funcs->invoke_api;
    jl_array_ptr_1d_push(out.temporary_roots, reinterpret_cast<jl_value_t *>(ci));
    if (!job.capture) {
        link_call_targets(job, world, stats);
        collect_cells(job);
    }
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
        stats.code_bytes += fn.Size;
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
    // A function whose own target attributes differ from the profile (an llvmcall
    // module may set them) is not compiled: the profile may not be changed per function.
    for (Function &F : module) {
        if (F.isDeclaration())
            continue;
        for (auto [key, value] : {std::pair{StringRef("target-cpu"), StringRef(profile.cpu)},
                                 std::pair{StringRef("target-features"), StringRef(profile.features)}})
            if (F.hasFnAttribute(key) && F.getFnAttribute(key).getValueAsString() != value)
                return Status::Unsupported;
    }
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
    if (job.capture && !relocatable(module)) {
        job.capture->reason = "ROOT";
        return Status::Unsupported;
    }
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

// Infers `mi`. Ok with `src` set when there is code to generate; Ok with `entry` set when the
// CodeInstance already has an entry.
Status infer(Job &job, jl_method_instance_t *mi, size_t world, CompileStats &stats, Entry &entry,
             jl_code_info_t *&src)
{
    jl_code_instance_t *ci = nullptr;
    JL_GC_PUSH1(&ci);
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
    if (src) {
        job.installed.entry.ci = ci;
        status = Status::Ok;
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

}

bool compiler_busy()
{
    return compiling;
}

const Entry *lookup(jl_code_instance_t *ci, size_t world)
{
    if (auto *code = find_code(ci, world))
        return &code->entry;
    return nullptr;
}

namespace {
struct Generation {
    Job &job;
    jl_code_info_t *src;
    size_t world;
    CompileStats &stats;
    Status status;
};

// On the compiler's stack: generates code and links and installs it. Each step builds state
// that a throw cannot unwind, so an allocation failure in it ends the process; a request
// that could not allocate the headroom first is refused before it starts.
void generate(void *arg)
{
    auto &g = *static_cast<Generation *>(arg);
    auto &job = g.job;
    if (!memory_available()) {
        g.status = Status::OutOfMemory;
        return;
    }
    jl_code_instance_t *ci = job.installed.entry.ci;
    {
        FatalAllocation fatal("WASI runtime code generation");
        g.status = emit(job, ci, g.src, g.world, g.stats);
    }
    if (g.status != Status::Ok)
        return;
    // The CodeInstance and the callees it calls directly must still be valid in the compile
    // world, and it must have no entry: a CodeInstance invalidated while this ran keeps its
    // validity up to the world it was invalidated in, so the code is published for those
    // worlds only.
    const StringRef names[] = {SpecName, InvokeName};
    const size_t world = g.world;
    FatalAllocation fatal("WASI runtime linking and installation");
    g.status = link(job.object, job.symbols, ArrayRef(names).take_front(job.invoke ? 2 : 1),
                    job.installed.code, g.stats.link, [&] {
                        for (auto *callee : job.bound)
                            if (!valid_world(callee, world))
                                return false;
                        return valid_world(ci, world) && jl_atomic_load_acquire(&ci->specptr.fptr) == nullptr;
                    });
}

void generate_template(void *arg)
{
    auto &g = *static_cast<Generation *>(arg);
    auto &job = g.job;
    FatalAllocation fatal("WASI package code generation");
    g.status = emit(job, job.installed.entry.ci, g.src, g.world, g.stats);
    if (g.status != Status::Ok)
        return;
    const StringRef names[] = {SpecName, InvokeName};
    auto &capture = *job.capture;
    capture.step = job.steps.step;
    capture.step_out = job.steps.step_out;
    g.status = make_template(job.object, names, capture.recipe);
}

}

Status emit_package(Capture &capture, jl_code_instance_t *ci, size_t world)
{
    if (compiling)
        return Status::Busy;
    if (!compiler_stack_contained() || !memory_available())
        return Status::Stack;
    auto job = std::make_unique<Job>();
    job->capture = &capture;
    job->installed.entry.ci = ci;
    CompileStats stats;
    Generation g{*job, nullptr, world, stats, Status::Unsupported};
    auto *ct = jl_current_task;
    JL_GC_PUSH2(&job->installed.roots, &g.src);
    JL_TRY {
        Active active;
        g.src = compile_source(ci);
        if (!g.src)
            g.status = Status::NoIR;
        else if (auto reason = check_source(g.src, world))
            capture.reason = reason;
        else
            jl_wasm_on_compiler_stack(generate_template, &g);
    }
    JL_CATCH {
        compiling = false;
        jl_wasm_allocation_failure_fatal = nullptr;
        jl_set_stack_limit(ct->ptls, ct);
        (void)job->context.release();
        (void)job->module.release();
        (void)job->output.release();
        (void)job->target.release();
        jl_rethrow();
    }
    JL_GC_POP();
    return g.status;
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
    if (!compiler_stack_contained())
        return Status::Stack;
    static const bool handlers = (jl_gc_set_cb_root_scanner(mark_installed, 1), remove_bad_alloc_error_handler(),
                                  install_bad_alloc_error_handler(llvm_out_of_memory), true);
    (void)handlers;

    auto job = std::make_unique<Job>();
    auto code = std::make_unique<Installed>();
    jl_code_info_t *src = nullptr;
    jl_task_t *ct = jl_current_task;
    bool thrown = false;
    JL_GC_PUSH2(&job->installed.roots, &src);
    JL_TRY {
        status = infer(*job, mi, world, *stats, *entry, src);
        if (status == Status::Ok && src) {
            Generation g{*job, src, world, *stats, Status::Ok};
            jl_wasm_on_compiler_stack(generate, &g);
            status = g.status;
        }
    }
    JL_CATCH {
        thrown = true;
        jl_wasm_allocation_failure_fatal = nullptr;
        jl_set_stack_limit(ct->ptls, ct);
        jl_value_t *e = jl_current_exception(ct);
        status = e == jl_memory_exception ? Status::OutOfMemory : Status::Unsupported;
        stats->task_stack = e == jl_stackovf_exception;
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
    auto &pending = job->installed;
    jl_code_instance_t *ci = pending.entry.ci;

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
    jl_set_stack_limit(ct->ptls, ct);
    publish(ci, installed->entry);
    *entry = installed->entry;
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

// Whether a CodeInstance that dispatch or an explicit request would compile is compiled
// here is the tiering policy's decision (wasm-jit-tier.cpp).
extern "C" JL_DLLEXPORT_CODEGEN int jl_compile_codeinst_impl(jl_code_instance_t *ci)
{
    return jl_wasm_tier_compile_codeinst(ci);
}

// C++ allocation in a build with the run-time compiler: as libc++'s, except that a failure
// ends the process with a message (out_of_memory) rather than raising std::bad_alloc, which
// nothing catches. The nothrow forms return null. libc++'s operator delete frees all of them.
// For tests: when nonzero, counts down the C++ allocations made while code is generated,
// linked and installed, and fails the one that brings it to zero.
extern "C" JL_DLLEXPORT size_t jl_wasm_jit_failing_allocation = 0;

namespace {
void *checked_allocation(void *p)
{
    if (p != nullptr && jl_wasm_jit_failing_allocation && jl_wasm_allocation_failure_fatal &&
        --jl_wasm_jit_failing_allocation == 0) {
        free(p);
        p = nullptr;
    }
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
