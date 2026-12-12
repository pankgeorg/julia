// This file is a part of Julia. License is MIT: https://julialang.org/license

//
// This file implements common functionality that is useful for the late GC frame
// lowering and final GC intrinsic lowering passes. See the corresponding header
// for docs.

#include "llvm-version.h"

#include "llvm/IR/Attributes.h"
#include "llvm/IR/DerivedTypes.h"
#include <llvm/IR/Function.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Type.h>
#include <llvm/Support/ErrorHandling.h>
#include <llvm/Support/MathExtras.h>
#include <llvm/Support/SaveAndRestore.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

#include "llvm-codegen-shared.h"
#include "julia_internal.h"
#include "julia_assert.h"
#include "llvm-pass-helpers.h"
#include "passes.h"
#include "runtime-layout.h"

using namespace llvm;

namespace {

constexpr StringLiteral RuntimeLayoutFlag = "julia.runtime.layout";

constexpr JuliaRuntimeLayout nativeRuntimeLayout() {
#define LAYOUT_VALUE(name, value) value,
    return {JL_RUNTIME_LAYOUT_FIELDS(LAYOUT_VALUE, sizeof(void*))};
#undef LAYOUT_VALUE
}

constexpr uint32_t JuliaRuntimeLayout::*LayoutFields[] = {
#define LAYOUT_FIELD(name, value) &JuliaRuntimeLayout::name,
    JL_RUNTIME_LAYOUT_FIELDS(LAYOUT_FIELD, 0)
#undef LAYOUT_FIELD
};

bool hasNativePointerSize(const Module &M) {
    const auto &DL = M.getDataLayout();
    return DL.isDefault() || DL.getPointerSize() == sizeof(void*);
}

uint32_t layoutInt(const MDNode &node, unsigned index) {
    auto *value = mdconst::dyn_extract_or_null<ConstantInt>(node.getOperand(index));
    if (!value || value->getBitWidth() != 32)
        report_fatal_error("invalid Julia runtime layout integer");
    return value->getZExtValue();
}

}

// Standalone passes and nested pipelines may see a different module on this thread.
static thread_local const Module *nativeModule = nullptr;

void runJuliaNativePipeline(ModulePassManager &MPM, Module &M, ModuleAnalysisManager &AM)
{
    SaveAndRestore<const Module *> scope(nativeModule, &M);
    MPM.run(M, AM);
}

JuliaRuntimeLayout getJuliaRuntimeLayout(const Module &M) {
    if (&M == nativeModule || !M.getTargetTriple().isWasm())
        return nativeRuntimeLayout();
    auto *flag = M.getModuleFlag(RuntimeLayoutFlag);
    if (!flag)
        report_fatal_error("Julia runtime layout record is required for a cross-target module");
    auto *node = dyn_cast<MDNode>(flag);
    if (!node || node->getNumOperands() != 4 + std::size(LayoutFields) ||
            layoutInt(*node, 0) != JL_RUNTIME_LAYOUT_VERSION)
        report_fatal_error("unsupported Julia runtime layout record");
    auto *triple = dyn_cast_or_null<MDString>(node->getOperand(1));
    const auto &DL = M.getDataLayout();
    unsigned wordSize = layoutInt(*node, 2);
    if (!triple || Triple(triple->getString()) != M.getTargetTriple() ||
            DL.isDefault() || wordSize != DL.getPointerSize() ||
            (wordSize != 4 && wordSize != 8) ||
            wordSize != (M.getTargetTriple().isArch64Bit() ? 8u : 4u))
        report_fatal_error("Julia runtime layout disagrees with module target or pointer size");
    for (unsigned AS = AddressSpace::FirstSpecial; AS <= AddressSpace::LastSpecial; ++AS) {
        if (DL.getPointerSize(AS) != wordSize ||
                DL.getIndexSize(AS) != DL.getIndexSize(0) ||
                DL.getPointerABIAlignment(AS) != DL.getPointerABIAlignment(0))
            report_fatal_error("Julia GC pointer geometry disagrees with the default address space");
    }
    JuliaRuntimeLayout layout;
    unsigned index = 3;
    for (auto field : LayoutFields)
        layout.*field = layoutInt(*node, index++);
    layout.pools = dyn_cast_or_null<MDNode>(node->getOperand(index));
    if (!layout.pools || layout.pools->getNumOperands() == 0 ||
            layout.tagSize != wordSize || layout.memorySize < wordSize ||
            layout.memoryLength > layout.memorySize - wordSize ||
            layout.memoryPointer > layout.memorySize - wordSize ||
            layout.memoryInlineOffset < layout.memorySize ||
            layout.memoryInlineOffset > layout.maxPoolPayload ||
            !isPowerOf2_32(layout.heapAlignment) || !isPowerOf2_32(layout.gcStateAlignment) ||
            layout.gcStateSafe > UINT8_MAX || layout.gcStateUnsafe > UINT8_MAX ||
            (layout.oldMarked | layout.permNotRemset | layout.permOrMarked) != GC_PERM_BITS ||
            !isPowerOf2_32(layout.maxAlign) || layout.primitive16Align > layout.maxAlign ||
            layout.primitive8Align > layout.primitive16Align ||
            layout.probeFieldOffset != alignTo(8, layout.primitive16Align) ||
            layout.probeSize != alignTo(layout.probeFieldOffset + 16, layout.primitive16Align))
        report_fatal_error("invalid Julia runtime layout");
#ifdef WITH_THIRD_PARTY_HEAP
    report_fatal_error("Julia runtime layout requires the stock collector");
#endif
    return layout;
}

void addJuliaRuntimeLayout(Module &M) {
#ifdef WITH_THIRD_PARTY_HEAP
    report_fatal_error("Julia runtime layout requires the stock collector");
#else
    auto &C = M.getContext();
    auto integer = [&](uint32_t n) { return ConstantAsMetadata::get(ConstantInt::get(Type::getInt32Ty(C), n)); };
#ifdef _CPU_WASM_
    constexpr bool runtimeIsWasm = true;
#else
    constexpr bool runtimeIsWasm = false;
#endif
    if (!hasNativePointerSize(M) || (M.getTargetTriple().isWasm() && !runtimeIsWasm))
        report_fatal_error("Julia cannot emit a runtime layout record for a different target");
    auto layout = nativeRuntimeLayout();
    if (M.getTargetTriple().isWasm())
        layout.gcStateAlignment = alignof(decltype(jl_tls_states_t::gc_state));
    SmallVector<Metadata *, 24> fields{
        integer(JL_RUNTIME_LAYOUT_VERSION), MDString::get(C, M.getTargetTriple().str()), integer(sizeof(void*))
    };
    for (auto field : LayoutFields)
        fields.push_back(integer(layout.*field));

    // Store the upper payload bound, object size and PTLS offset of each reachable pool.
    SmallVector<Metadata *, 64> pools;
    for (unsigned payload = 0; payload <= layout.maxPoolPayload;) {
        int objectSize;
        int offset = jl_gc_classify_pools(payload, &objectSize);
        if (offset < 0 || objectSize < int(payload + layout.tagSize))
            report_fatal_error("invalid Julia GC pool classification");
        unsigned upperBound = objectSize - layout.tagSize;
        pools.push_back(MDNode::get(C, {integer(upperBound), integer(objectSize), integer(offset)}));
        payload = upperBound + 1;
    }
    fields.push_back(MDNode::get(C, pools));
    M.addModuleFlag(Module::Error, RuntimeLayoutFlag, MDNode::get(C, fields));
    getJuliaRuntimeLayout(M);
#endif
}

int JuliaRuntimeLayout::classifyPool(uint64_t payload, int &objectSize) const {
    if (!pools)
        return jl_gc_classify_pools(payload, &objectSize);
    if (payload > maxPoolPayload)
        return -1;
    int offset = -1;
    uint32_t nextPayload = 0;
    for (const auto &operand : pools->operands()) {
        auto *pool = dyn_cast_or_null<MDNode>(operand);
        if (!pool || pool->getNumOperands() != 3)
            report_fatal_error("invalid Julia GC pool record");
        uint32_t upperBound = layoutInt(*pool, 0);
        uint32_t size = layoutInt(*pool, 1);
        uint32_t poolOffset = layoutInt(*pool, 2);
        if (upperBound < nextPayload || upperBound > maxPoolPayload ||
                size < tagSize || size - tagSize != upperBound ||
                size > INT_MAX || poolOffset > INT_MAX)
            report_fatal_error("invalid Julia GC pool bounds");
        nextPayload = upperBound + 1;
        if (offset < 0 && payload <= upperBound) {
            objectSize = size;
            offset = poolOffset;
        }
    }
    if (nextPayload - 1 != maxPoolPayload)
        report_fatal_error("incomplete Julia GC pool layout");
    return offset;
}


uint64_t getJuliaRuntimeLayoutFingerprint(const Module &M)
{
    auto layout = getJuliaRuntimeLayout(M);
    if (!layout.pools)
        report_fatal_error("Julia WASI code requires a runtime layout record");

    uint64_t hash = JL_RUNTIME_LAYOUT_HASH_INIT;
    auto append = [&](uint32_t word) { hash = jl_hash_runtime_layout_word(hash, word); };
    append(JL_RUNTIME_LAYOUT_VERSION);
    append(M.getDataLayout().getPointerSize());
    for (auto field : LayoutFields)
        append(layout.*field);
    int objectSize;
    layout.classifyPool(0, objectSize);
    for (const auto &operand : layout.pools->operands()) {
        auto &pool = *cast<MDNode>(operand);
        for (unsigned i = 0; i < 3; ++i)
            append(layoutInt(pool, i));
    }
    return hash;
}

PreservedAnalyses CheckJuliaRuntimeLayoutPass::run(Module &M, ModuleAnalysisManager &)
{
    if (!M.getTargetTriple().isOSWASI())
        return PreservedAnalyses::all();
    uint64_t hash = getJuliaRuntimeLayoutFingerprint(M);

    auto &C = M.getContext();
    auto *voidTy = Type::getVoidTy(C);
    auto *i64Ty = Type::getInt64Ty(C);
    auto *init = Function::Create(FunctionType::get(voidTy, false), GlobalValue::InternalLinkage,
                                  "jl_verify_image_runtime_layout", M);
    auto check = M.getOrInsertFunction("jl_check_runtime_layout", voidTy, i64Ty);
    auto profile = getJuliaWasmTargetProfile(M);
    init->addFnAttr("target-cpu", profile.cpu);
    init->addFnAttr("target-features", profile.features);
    IRBuilder<> builder(BasicBlock::Create(C, "entry", init));
    builder.CreateCall(check, ConstantInt::get(i64Ty, hash));
    builder.CreateRetVoid();
    // Validate every linked object before WASI starts the image.
    appendToGlobalCtors(M, init, 0);
    return PreservedAnalyses::none();
}


JuliaPassContext::JuliaPassContext()
    : T_prjlvalue(nullptr),

        tbaa_gcframe(nullptr), tbaa_tag(nullptr),

        pgcstack_getter(nullptr), adoptthread_func(nullptr), gcroot_flush_func(nullptr),
        gc_preserve_begin_func(nullptr), gc_preserve_end_func(nullptr),
        pointer_from_objref_func(nullptr), gc_loaded_func(nullptr), alloc_obj_func(nullptr),
        alloc_memory_func(nullptr),
        typeof_func(nullptr), blackbox_func(nullptr), object_write_barrier_func(nullptr),
        field_write_barrier_p11_func(nullptr), field_write_barrier_p13_func(nullptr),
        pop_handler_noexcept_func(nullptr),
        call_func(nullptr), call2_func(nullptr), call3_func(nullptr), module(nullptr)
{
}

void JuliaPassContext::initFunctions(Module &M)
{
    module = &M;
    LLVMContext &llvmctx = M.getContext();

    tbaa_gcframe = tbaa_make_child_with_context(llvmctx, "jtbaa_gcframe").first;
    MDNode *tbaa_data;
    MDNode *tbaa_data_scalar;
    std::tie(tbaa_data, tbaa_data_scalar) = tbaa_make_child_with_context(llvmctx, "jtbaa_data");
    tbaa_tag = tbaa_make_child_with_context(llvmctx, "jtbaa_tag", tbaa_data_scalar).first;

    pgcstack_getter = M.getFunction("julia.get_pgcstack");
    adoptthread_func = M.getFunction("julia.get_pgcstack_or_new");
    gcroot_flush_func = M.getFunction("julia.gcroot_flush");
    gc_preserve_begin_func = M.getFunction("llvm.julia.gc_preserve_begin");
    gc_preserve_end_func = M.getFunction("llvm.julia.gc_preserve_end");
    pointer_from_objref_func = M.getFunction("julia.pointer_from_objref");
    gc_loaded_func = M.getFunction("julia.gc_loaded");
    typeof_func = M.getFunction("julia.typeof");
    blackbox_func = M.getFunction("julia.blackbox");
    field_write_barrier_p11_func = M.getFunction("julia.field_write_barrier.p11");
    field_write_barrier_p13_func = M.getFunction("julia.field_write_barrier.p13");
    object_write_barrier_func = M.getFunction("julia.object_write_barrier");
    alloc_obj_func = M.getFunction("julia.gc_alloc_obj");
    alloc_memory_func = M.getFunction("julia.gc_alloc_memory");
    pop_handler_noexcept_func = M.getFunction(XSTR(jl_pop_handler_noexcept));
    call_func = M.getFunction("julia.call");
    call2_func = M.getFunction("julia.call2");
    call3_func = M.getFunction("julia.call3");
}

void JuliaPassContext::initAll(Module &M)
{
    // First initialize the functions.
    initFunctions(M);

    // Then initialize types and metadata nodes.
    auto &ctx = M.getContext();

    // Construct derived types.
    T_prjlvalue = JuliaType::get_prjlvalue_ty(ctx);
    if (&M == nativeModule) {
        layout = nativeRuntimeLayout();
        gcLayout = runtimeGCLayout;
        return;
    }
    layout = getJuliaRuntimeLayout(M);
    gcLayout = layout.isWasm() ? getJuliaGCLayout(M, layout) : runtimeGCLayout;
}

Value *JuliaPassContext::get_current_ptls_from_task(IRBuilder<> &builder, Value *task, MDNode *tbaa) const
{
    return ::get_current_ptls_from_task(builder, task, tbaa, gcLayout);
}

void JuliaPassContext::emit_gc_safepoint(IRBuilder<> &builder, Type *size, Value *ptls, MDNode *tbaa, bool final) const
{
    ::emit_gc_safepoint(builder, size, ptls, tbaa, final, gcLayout);
}

llvm::Value *JuliaPassContext::getPGCstack(llvm::Function &F) const
{
    if (pgcstack_getter || adoptthread_func) {
        for (auto &I : F.getEntryBlock()) {
            if (CallInst *callInst = dyn_cast<CallInst>(&I)) {
                Value *callee = callInst->getCalledOperand();
                if ((pgcstack_getter && callee == pgcstack_getter) ||
                    (adoptthread_func && callee == adoptthread_func)) {
                    return callInst;
                }
            }
        }
    }
    for (auto &arg : F.args()) {
        // Check for the "gcstack" attribute
        AttributeSet attrs = F.getAttributes().getParamAttrs(arg.getArgNo());
        if (attrs.hasAttribute("gcstack")) {
            return &arg;
        }
    }
    return nullptr;
}

std::optional<size_t> JuliaPassContext::getInlineMemorySize(const CallInst *call) const
{
    if (!alloc_memory_func || call->getCalledOperand() != alloc_memory_func)
        return std::nullopt;
    auto nbytes = dyn_cast<ConstantInt>(call->getArgOperand(1));
    if (layout.isWasm()) {
        if (!nbytes || nbytes->getZExtValue() > layout.maxPoolPayload - layout.memoryInlineOffset)
            return std::nullopt;
        return layout.memoryInlineOffset + nbytes->getZExtValue();
    }
    if (!nbytes || !jl_genericmemory_data_inline(nbytes->getZExtValue()))
        return std::nullopt;
    return JL_GENERICMEMORY_INLINE_DATA_OFFSET + nbytes->getZExtValue();
}

llvm::Function *JuliaPassContext::getOrNull(
    const jl_intrinsics::IntrinsicDescription &desc) const
{
    return module->getFunction(desc.name);
}

llvm::Function *JuliaPassContext::getOrDeclare(
    const jl_intrinsics::IntrinsicDescription &desc)
{
    auto local = getOrNull(desc);
    if (local) {
        // If the function exists already, then we'll
        // just return it.
        return local;
    }
    else {
        // Otherwise, we'll declare it and add it to the module.
        // Declare the function.
        auto T_size = module->getDataLayout().getIntPtrType(module->getContext());
        auto func = desc.declare(T_size);
        // Add it to the function list.
        module->getFunctionList().push_back(func);
        // Return the newly created function.
        return func;
    }
}

namespace jl_intrinsics {
    static const char *GET_GC_FRAME_SLOT_NAME = "julia.get_gc_frame_slot";
    static const char *GC_ALLOC_BYTES_NAME = "julia.gc_alloc_bytes";
    static const char *NEW_GC_FRAME_NAME = "julia.new_gc_frame";
    static const char *PUSH_GC_FRAME_NAME = "julia.push_gc_frame";
    static const char *POP_GC_FRAME_NAME = "julia.pop_gc_frame";
    static const char *QUEUE_GC_ROOT_NAME = "julia.queue_gc_root";
    static const char *SAFEPOINT_NAME = "julia.safepoint";
    static const char *OBJECT_WRITE_BARRIER_NAME = "julia.object_write_barrier";

    // Annotates a function with attributes suitable for GC allocation
    // functions. Specifically, the return value is marked noalias and nonnull.
    static Function *addGCAllocAttributes(Function *target)
    {
        auto FnAttrs = AttrBuilder(target->getContext());
        FnAttrs.addMemoryAttr(MemoryEffects::argMemOnly(ModRefInfo::Ref) | MemoryEffects::inaccessibleMemOnly(ModRefInfo::ModRef));
        FnAttrs.addAllocKindAttr(AllocFnKind::Alloc);
        FnAttrs.addAttribute(Attribute::WillReturn);
        FnAttrs.addAttribute(Attribute::NoUnwind);
        target->addFnAttrs(FnAttrs);
        target->addRetAttr(Attribute::NoAlias);
        target->addRetAttr(Attribute::NonNull);
        return target;
    }

    const IntrinsicDescription getGCFrameSlot(
        GET_GC_FRAME_SLOT_NAME,
        [](Type *T_size) {
            auto &ctx = T_size->getContext();
            auto T_pprjlvalue = JuliaType::get_pprjlvalue_ty(ctx);
            return Function::Create(
                FunctionType::get(
                    T_pprjlvalue,
                    {T_pprjlvalue, Type::getInt32Ty(ctx)},
                    false),
                Function::ExternalLinkage,
                GET_GC_FRAME_SLOT_NAME);
        });

    const IntrinsicDescription GCAllocBytes(
        GC_ALLOC_BYTES_NAME,
        [](Type *T_size) {
            auto &ctx = T_size->getContext();
            auto T_prjlvalue = JuliaType::get_prjlvalue_ty(ctx);
            auto intrinsic = Function::Create(
                FunctionType::get(
                    T_prjlvalue,
                    { PointerType::get(ctx, 0),
                        T_size,
                        T_size }, // type
                    false),
                Function::ExternalLinkage,
                GC_ALLOC_BYTES_NAME);
            intrinsic->addFnAttr(Attribute::getWithAllocSizeArgs(ctx, 1, std::nullopt));
            return addGCAllocAttributes(intrinsic);
        });

    const IntrinsicDescription newGCFrame(
        NEW_GC_FRAME_NAME,
        [](Type *T_size) {
            auto &ctx = T_size->getContext();
            auto T_pprjlvalue = JuliaType::get_pprjlvalue_ty(ctx);
            auto intrinsic = Function::Create(
                FunctionType::get(T_pprjlvalue, {Type::getInt32Ty(ctx)}, false),
                Function::ExternalLinkage,
                NEW_GC_FRAME_NAME);
            intrinsic->addRetAttr(Attribute::NoAlias);
            intrinsic->addRetAttr(Attribute::NonNull);

            return intrinsic;
        });

    const IntrinsicDescription pushGCFrame(
        PUSH_GC_FRAME_NAME,
        [](Type *T_size) {
            auto &ctx = T_size->getContext();
            auto T_pprjlvalue = JuliaType::get_pprjlvalue_ty(ctx);
            return Function::Create(
                FunctionType::get(
                    Type::getVoidTy(ctx),
                    {T_pprjlvalue, Type::getInt32Ty(ctx)},
                    false),
                Function::ExternalLinkage,
                PUSH_GC_FRAME_NAME);
        });

    const IntrinsicDescription popGCFrame(
        POP_GC_FRAME_NAME,
        [](Type *T_size) {
            auto &ctx = T_size->getContext();
            auto T_pprjlvalue = JuliaType::get_pprjlvalue_ty(ctx);
            return Function::Create(
                FunctionType::get(
                    Type::getVoidTy(ctx),
                    {T_pprjlvalue},
                    false),
                Function::ExternalLinkage,
                POP_GC_FRAME_NAME);
        });

    const IntrinsicDescription queueGCRoot(
        QUEUE_GC_ROOT_NAME,
        [](Type *T_size) {
            auto &ctx = T_size->getContext();
            auto T_prjlvalue = JuliaType::get_prjlvalue_ty(ctx);
            auto intrinsic = Function::Create(
                FunctionType::get(
                    Type::getVoidTy(ctx),
                    { T_prjlvalue },
                    false),
                Function::ExternalLinkage,
                QUEUE_GC_ROOT_NAME);
            intrinsic->setMemoryEffects(MemoryEffects::inaccessibleOrArgMemOnly());
            return intrinsic;
        });

    const IntrinsicDescription objectWriteBarrier(
        OBJECT_WRITE_BARRIER_NAME,
        [](Type *T_size) {
            auto &ctx = T_size->getContext();
            auto T_prjlvalue = JuliaType::get_prjlvalue_ty(ctx);
            auto FT = FunctionType::get(Type::getVoidTy(ctx), {T_prjlvalue}, true);
            auto intrinsic = Function::Create(FT, Function::ExternalLinkage, OBJECT_WRITE_BARRIER_NAME);
            intrinsic->setAttributes(getWriteBarrierAttributes(ctx));
            return intrinsic;
        });

    const IntrinsicDescription safepoint(
        SAFEPOINT_NAME,
        [](Type *T_size) {
            auto &ctx = T_size->getContext();
            auto T_psize = PointerType::getUnqual(ctx);
            auto intrinsic = Function::Create(
                FunctionType::get(
                    Type::getVoidTy(ctx),
                    {T_psize},
                    false),
                Function::ExternalLinkage,
                SAFEPOINT_NAME);
            intrinsic->setMemoryEffects(MemoryEffects::inaccessibleOrArgMemOnly());
            return intrinsic;
        });
}

namespace jl_well_known {
    static const char *GC_BIG_ALLOC_NAME = XSTR(jl_gc_big_alloc);
    static const char *GC_SMALL_ALLOC_NAME = XSTR(jl_gc_small_alloc);
    static const char *GC_QUEUE_ROOT_NAME = XSTR(jl_gc_queue_root);
    static const char *GC_ALLOC_TYPED_NAME = XSTR(jl_gc_alloc_typed);
    static const char *GC_ALLOC_GENERICMEMORY_NAME = XSTR(jl_alloc_genericmemory_unchecked);

    using jl_intrinsics::addGCAllocAttributes;

    // The small and big allocators take a size including the hidden GC header but
    // return a pointer after it. They cannot use `allocsize`, which would describe
    // the returned pointer as the base of an allocation of the full object size.

    const WellKnownFunctionDescription GCBigAlloc(
        GC_BIG_ALLOC_NAME,
        [](Type *T_size) {
            auto &ctx = T_size->getContext();
            auto T_prjlvalue = JuliaType::get_prjlvalue_ty(ctx);
            auto bigAllocFunc = Function::Create(
                FunctionType::get(
                    T_prjlvalue,
                    { PointerType::get(ctx, 0), T_size , T_size},
                    false),
                Function::ExternalLinkage,
                GC_BIG_ALLOC_NAME);
            return addGCAllocAttributes(bigAllocFunc);
        });

    const WellKnownFunctionDescription GCSmallAlloc(
        GC_SMALL_ALLOC_NAME,
        [](Type *T_size) {
            auto &ctx = T_size->getContext();
            auto T_prjlvalue = JuliaType::get_prjlvalue_ty(ctx);
            auto smallAllocFunc = Function::Create(
                FunctionType::get(
                    T_prjlvalue,
                    { PointerType::get(ctx, 0), Type::getInt32Ty(ctx), Type::getInt32Ty(ctx), T_size },
                    false),
                Function::ExternalLinkage,
                GC_SMALL_ALLOC_NAME);
            return addGCAllocAttributes(smallAllocFunc);
        });

    const WellKnownFunctionDescription GCQueueRoot(
        GC_QUEUE_ROOT_NAME,
        [](Type *T_size) {
            auto &ctx = T_size->getContext();
            auto T_prjlvalue = JuliaType::get_prjlvalue_ty(ctx);
            auto func = Function::Create(
                FunctionType::get(
                    Type::getVoidTy(ctx),
                    { T_prjlvalue },
                    false),
                Function::ExternalLinkage,
                GC_QUEUE_ROOT_NAME);
            func->setMemoryEffects(MemoryEffects::inaccessibleOrArgMemOnly());
            return func;
        });

    const WellKnownFunctionDescription GCAllocTyped(
        GC_ALLOC_TYPED_NAME,
        [](Type *T_size) {
            auto &ctx = T_size->getContext();
            auto T_prjlvalue = JuliaType::get_prjlvalue_ty(ctx);
            auto allocTypedFunc = Function::Create(
                FunctionType::get(
                    T_prjlvalue,
                    { PointerType::get(ctx, 0),
                        T_size,
                        T_size }, // type
                    false),
                Function::ExternalLinkage,
                GC_ALLOC_TYPED_NAME);
            allocTypedFunc->addFnAttr(Attribute::getWithAllocSizeArgs(ctx, 1, std::nullopt));
            return addGCAllocAttributes(allocTypedFunc);
        });

    const WellKnownFunctionDescription GCAllocGenericMemory(
        GC_ALLOC_GENERICMEMORY_NAME,
        [](Type *T_size) {
            auto &ctx = T_size->getContext();
            auto T_prjlvalue = JuliaType::get_prjlvalue_ty(ctx);
            auto func = Function::Create(
                FunctionType::get(
                    T_prjlvalue,
                    { PointerType::get(ctx, 0),
                        T_size,
                        PointerType::get(ctx, 0) }, // type
                    false),
                Function::ExternalLinkage,
                GC_ALLOC_GENERICMEMORY_NAME);
            return addGCAllocAttributes(func);
        });

}

// return how many Special pointers are in T (count > 0),
// and if there is anything else in T (all == false)
CountTrackedPointers::CountTrackedPointers(Type *T, bool ignore_loaded) {
    if (isa<PointerType>(T)) {
        if (isSpecialPtr(T)) {
            if (ignore_loaded && T->getPointerAddressSpace() == AddressSpace::Loaded)
                return;
            count++;
            if (T->getPointerAddressSpace() != AddressSpace::Tracked)
                derived = true;
        }
    } else if (isa<StructType>(T) || isa<ArrayType>(T) || isa<VectorType>(T)) {
        for (Type *ElT : T->subtypes()) {
            auto sub = CountTrackedPointers(ElT, ignore_loaded);
            count += sub.count;
            all &= sub.all;
            derived |= sub.derived;
        }
        if (isa<ArrayType>(T))
            count *= cast<ArrayType>(T)->getNumElements();
        else if (isa<VectorType>(T)) {
            ElementCount EC = cast<VectorType>(T)->getElementCount();
            count *= EC.getKnownMinValue();
        }
    }
    if (count == 0)
        all = false;
}

static unsigned getCompositeNumElements(Type *T) {
    if (auto *ST = dyn_cast<StructType>(T))
        return ST->getNumElements();
    else if (auto *AT = dyn_cast<ArrayType>(T))
        return AT->getNumElements();
    else {
        ElementCount EC = cast<VectorType>(T)->getElementCount();
        return EC.getKnownMinValue();
    }
}

// Walk through a Type, and record the element path to every tracked value inside
static void TrackCompositeType(Type *T, SmallVector<unsigned, 0> &Idxs, SmallVector<SmallVector<unsigned, 0>, 0> &Numberings) {
    if (isa<PointerType>(T)) {
        if (isSpecialPtr(T))
            Numberings.push_back(Idxs);
    }
    else if (isa<StructType>(T) || isa<ArrayType>(T) || isa<VectorType>(T)) {
        unsigned Idx, NumEl = getCompositeNumElements(T);
        for (Idx = 0; Idx < NumEl; Idx++) {
            Idxs.push_back(Idx);
            Type *ElT = GetElementPtrInst::getTypeAtIndex(T, Idx);
            TrackCompositeType(ElT, Idxs, Numberings);
            Idxs.pop_back();
        }
    }
}

SmallVector<SmallVector<unsigned, 0>, 0> TrackCompositeType(Type *T) {
    SmallVector<unsigned, 0> Idxs;
    SmallVector<SmallVector<unsigned, 0>, 0> Numberings;
    TrackCompositeType(T, Idxs, Numberings);
    return Numberings;
}

// True iff the triple guarantees FMA without needing multiversioning;
// used by MultiVersioning to skip clone emission for have_fma callers.
std::optional<bool> always_have_fma(Function &intr, const Triple &TT) JL_NOTSAFEPOINT
{
    if (TT.isAArch64()) {
        StringRef typ = intr.getName().substr(strlen("julia.cpu.have_fma."));
        if (typ == "f32" || typ == "f64")
            return true;
        // Half-precision FMA depends on the fullfp16 extension
    }
    return std::nullopt;
}
