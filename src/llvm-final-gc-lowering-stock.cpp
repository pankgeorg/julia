// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "llvm-gc-interface-passes.h"

#define DEBUG_TYPE "final_gc_lowering"
STATISTIC(GCAllocBytesCount, "Number of lowered GCAllocBytesFunc intrinsics");

Value* FinalLowerGC::lowerGCAllocBytes(CallInst *target, Function &F)
{
    ++GCAllocBytesCount;
    CallInst *newI;

    IRBuilder<> builder(target);
    auto ptls = target->getArgOperand(0);
    auto type = target->getArgOperand(2);
    bool isWasm = F.getParent()->getTargetTriple().isWasm();
    uint64_t derefBytes = 0;
    if (auto CI = dyn_cast<ConstantInt>(target->getArgOperand(1))) {
        uint64_t sz = isWasm ? CI->getZExtValue() : (size_t)CI->getZExtValue();
        int osize;
        int offset = isWasm ? layout.classifyPool(sz, osize) : jl_gc_classify_pools(sz, &osize);
        if (offset < 0) {
            uint64_t allocSize = isWasm ? sz + layout.tagSize : (size_t)sz + sizeof(void*);
            newI = builder.CreateCall(
                bigAllocFunc,
                { ptls, ConstantInt::get(T_size, allocSize), type });
            if (sz > 0)
                derefBytes = sz;
        }
        else {
            auto pool_offs = ConstantInt::get(Type::getInt32Ty(F.getContext()), offset);
            auto pool_osize = ConstantInt::get(Type::getInt32Ty(F.getContext()), osize);
            newI = builder.CreateCall(smallAllocFunc, { ptls, pool_offs, pool_osize, type });
            if (sz > 0)
                derefBytes = sz;
        }
    } else {
        auto size = builder.CreateZExtOrTrunc(target->getArgOperand(1), T_size);
        // allocTypedFunc does not include the type tag in the allocation size!
        newI = builder.CreateCall(allocTypedFunc, { ptls, size, type });
        derefBytes = isWasm ? F.getParent()->getDataLayout().getPointerSize() : sizeof(void*);
    }
    newI->setAttributes(newI->getCalledFunction()->getAttributes());
    if (isWasm) {
        Align align = std::max(target->getRetAlign().valueOrOne(),
                               F.getParent()->getDataLayout().getPointerABIAlignment(0));
        newI->addRetAttr(Attribute::getWithAlignment(F.getContext(), align));
    }
    else {
        unsigned align = std::max((unsigned)target->getRetAlign().valueOrOne().value(), (unsigned)sizeof(void*));
        newI->addRetAttr(Attribute::getWithAlignment(F.getContext(), Align(align)));
    }
    if (derefBytes > 0)
        newI->addDereferenceableRetAttr(derefBytes);
    newI->takeName(target);
    return newI;
}

void FinalLowerGC::lowerWriteBarrier(CallInst *target, Function &F) {
    auto parent = target->getArgOperand(0);
    // A NULL child means a field is being cleared (e.g. memoryrefunset!): no
    // young object is stored, so the generational barrier never needs to
    // remember the parent for it. Skip such children and never load their tag
    // (which would dereference null). If every child is NULL there is nothing
    // to remember, so emit no barrier; the caller erases the call.
    SmallVector<Value*, 8> children;
    for (Value *child : writeBarrierChildren(target)) {
        if (isa<ConstantPointerNull>(child->stripPointerCasts()))
            continue;
        children.push_back(child);
    }
    if (children.empty())
        return;
    IRBuilder<> builder(target);
    builder.SetCurrentDebugLocation(target->getDebugLoc());
    auto parTag = EmitLoadTag(builder, T_size, parent, tbaa_tag);
    bool isWasm = F.getParent()->getTargetTriple().isWasm();
    unsigned oldMarked = isWasm ? layout.oldMarked : GC_OLD_MARKED;
    auto parBits = builder.CreateAnd(parTag, oldMarked, "parent_bits");
    auto parOldMarked = builder.CreateICmpEQ(parBits, ConstantInt::get(T_size, oldMarked), "parent_old_marked");
    auto mayTrigTerm = SplitBlockAndInsertIfThen(parOldMarked, target, false);
    builder.SetInsertPoint(mayTrigTerm);
    mayTrigTerm->getParent()->setName("may_trigger_wb");
    // The same rule as `jl_gc_wb_must_remember`: remember the parent if the lowest
    // child level (young 0, old 1, permanent 9; the AND of the tags takes the minimum)
    // is at most the parent's threshold (4 if permanent but not in the image remset, else 0).
    auto parThreshold = builder.CreateAnd(parTag, isWasm ? layout.permNotRemset : GC_PERM_NOT_REMSET, "parent_threshold");
    Value *chldTags = NULL;
    for (Value *child : children) {
        Value *chldTag = EmitLoadTag(builder, T_size, child, tbaa_tag);
        chldTags = chldTags ? builder.CreateAnd(chldTags, chldTag, "child_tags") : chldTag;
    }
    assert(chldTags); // children is non-empty
    auto chldLevel = builder.CreateAnd(chldTags, isWasm ? layout.permOrMarked : (GC_PERM | GC_MARKED), "child_level");
    auto shouldTrigger = builder.CreateICmpULE(chldLevel, parThreshold, "should_trigger_wb");
    MDBuilder MDB(parent->getContext());
    SmallVector<uint32_t, 2> Weights{1, 9};
    auto trigTerm = SplitBlockAndInsertIfThen(shouldTrigger, mayTrigTerm, false,
                                                MDB.createBranchWeights(Weights));
    trigTerm->getParent()->setName("trigger_wb");
    builder.SetInsertPoint(trigTerm);
    builder.CreateCall(getOrDeclare(jl_intrinsics::queueGCRoot), parent);
}
