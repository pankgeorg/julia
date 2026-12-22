// This file is a part of Julia. License is MIT: https://julialang.org/license

// WebAssembly lowers setjmp onto exception handling (WebAssemblyLowerEmscriptenEHSjLj):
// every call that may longjmp becomes an invoke unwinding to one dispatch block,
// which jumps back to the instruction after the setjmp that the longjmp targets.
// The lowering then rebuilds SSA form, so each value that is used after a return of
// setjmp gets a PHI in that dispatch block with one entry per invoke, and the
// backend gives each such PHI a stack slot stored on every incoming edge. A
// function's stores then grow with its calls times its values live across a
// setjmp, quadratic in the size of a function with `try`.
//
// This pass runs before that lowering and leaves it nothing to rebuild. A value
// whose definition does not dominate one of its uses once every return point of
// setjmp is reachable from the function's entry (the edges the lowering adds) is
// either
// - an address with constant offsets from a static alloca of the entry block,
//   which is recomputed at each such use, or
// - kept in a slot of its own: stored once where it is defined, and loaded at
//   each such use; its other uses keep the value. A value defined by an invoke,
//   which has no place after it in its block for the store, is demoted to a stack
//   slot with DemoteRegToStack instead.
// A longjmp back to a setjmp return point finds in the slot the value the last
// execution of the definition stored. That definition executed before the setjmp
// call (it dominated the use in the function as written), so this is the value
// the use sees natively, where setjmp returns again with the frame as it was.
// Every alloca, static or not, and the result of setjmp, which the lowering
// replaces, are left as they are.
// The lowering also rebuilds a PHI operand that comes from outside the block that
// ends the PHI's incoming edge once it splits blocks at calls, unless the operand
// dominates the PHI's whole block; such an operand is first copied with a freeze at
// the end of its incoming block. The freeze returns its operand unless that is
// poison, where any value it returns refines the PHI's.

#include "llvm-version.h"
#include "wasm-setjmp.h"

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/Local.h>

using namespace llvm;

namespace {

bool isEntryStaticAlloca(const Value *V, const BasicBlock *Entry)
{
    auto *AI = dyn_cast<AllocaInst>(V);
    return AI && AI->getParent() == Entry && AI->isStaticAlloca();
}

// An address with constant offsets from a static alloca of the entry block.
bool isFrameAddress(const Value *V, const BasicBlock *Entry)
{
    if (isEntryStaticAlloca(V, Entry))
        return true;
    if (auto *GEP = dyn_cast<GetElementPtrInst>(V))
        return GEP->hasAllConstantIndices() && isFrameAddress(GEP->getPointerOperand(), Entry);
    if (isa<BitCastInst>(V) || isa<AddrSpaceCastInst>(V))
        return isFrameAddress(cast<Instruction>(V)->getOperand(0), Entry);
    return false;
}

Instruction *recompute(Instruction *I, Instruction *Before, const BasicBlock *Entry)
{
    Instruction *Copy = I->clone();
    Copy->setName(I->getName());
    for (Use &Op : Copy->operands()) {
        auto *OpI = dyn_cast<Instruction>(Op.get());
        if (OpI && !isEntryStaticAlloca(OpI, Entry))
            Op.set(recompute(OpI, Before, Entry));
    }
    Copy->insertBefore(Before->getIterator());
    return Copy;
}

// The instruction before which a value for use U is made available: the user,
// or the end of the incoming block of a PHI.
Instruction *availableBefore(const Use &U)
{
    auto *User = cast<Instruction>(U.getUser());
    if (auto *PN = dyn_cast<PHINode>(User))
        return PN->getIncomingBlock(U)->getTerminator();
    return User;
}

} // namespace

PreservedAnalyses WasmSetjmpValuesPass::run(Function &F, FunctionAnalysisManager &AM)
{
    Function *Setjmp = F.getParent()->getFunction("setjmp");
    if (!Setjmp || F.isDeclaration())
        return PreservedAnalyses::all();
    SmallVector<CallBase *, 8> Calls;
    for (User *U : Setjmp->users())
        if (auto *CB = dyn_cast<CallBase>(U))
            if (CB->getFunction() == &F && CB->getCalledOperand() == Setjmp)
                Calls.push_back(CB);
    if (Calls.empty())
        return PreservedAnalyses::all();

    // The lowering splits blocks after each call, and treats a PHI operand defined
    // outside the PHI's incoming block as available only where it dominates the
    // PHI's whole block, in the function as lowered. Such an operand is taken from
    // a copy just before the terminator of its incoming block instead, which stays
    // in the block the PHI names.
    for (BasicBlock &BB : F) {
        for (PHINode &PN : BB.phis()) {
            DenseMap<std::pair<Value *, BasicBlock *>, Value *> Copies;
            for (unsigned i = 0; i < PN.getNumIncomingValues(); i++) {
                auto *V = dyn_cast<Instruction>(PN.getIncomingValue(i));
                BasicBlock *From = PN.getIncomingBlock(i);
                if (!V || isEntryStaticAlloca(V, &F.getEntryBlock()))
                    continue;
                if (V->getParent() == From && !isa<CallBase>(V) &&
                    none_of(make_range(std::next(V->getIterator()), From->end()),
                            [](const Instruction &I) { return isa<CallBase>(I); }))
                    continue;
                auto &Copy = Copies[{V, From}];
                if (!Copy)
                    Copy = new FreezeInst(V, V->getName() + ".fr", From->getTerminator()->getIterator());
                PN.setIncomingValue(i, Copy);
            }
        }
    }

    // Each return point of setjmp starts a block, which a temporary root block
    // reaches as it reaches the entry block.
    SmallVector<BasicBlock *, 8> Returns;
    for (CallBase *CB : Calls)
        Returns.push_back(SplitBlock(CB->getParent(), CB->getNextNode()));
    BasicBlock *Entry = &F.getEntryBlock();
    LLVMContext &C = F.getContext();
    BasicBlock *Root = BasicBlock::Create(C, "", &F, Entry);
    auto *Int32 = Type::getInt32Ty(C);
    auto *Dispatch = SwitchInst::Create(ConstantInt::get(Int32, 0), Entry, Returns.size(), Root);
    for (size_t i = 0; i < Returns.size(); i++)
        Dispatch->addCase(ConstantInt::get(Int32, i + 1), Returns[i]);

    SmallVector<std::pair<Instruction *, SmallVector<Use *, 4>>, 16> Values;
    {
        DominatorTree DT(F);
        for (BasicBlock &BB : F) {
            if (&BB == Root)
                continue;
            for (Instruction &I : BB) {
                if (I.getType()->isVoidTy() || I.getType()->isTokenTy() || isa<AllocaInst>(I))
                    continue;
                if (auto *CB = dyn_cast<CallBase>(&I))
                    if (CB->getCalledOperand() == Setjmp)
                        continue;
                SmallVector<Use *, 4> Uses;
                for (Use &U : I.uses())
                    if (!DT.dominates(&I, U))
                        Uses.push_back(&U);
                if (!Uses.empty())
                    Values.emplace_back(&I, std::move(Uses));
            }
        }
    }
    Dispatch->eraseFromParent();
    Root->eraseFromParent();

    const DataLayout &DL = F.getDataLayout();
    for (auto &[I, Uses] : Values) {
        if (isFrameAddress(I, Entry)) {
            DenseMap<BasicBlock *, Instruction *> AtEnd;
            for (Use *U : Uses) {
                Instruction *Before = availableBefore(*U);
                if (isa<PHINode>(U->getUser())) {
                    auto &Copy = AtEnd[Before->getParent()];
                    if (!Copy)
                        Copy = recompute(I, Before, Entry);
                    U->set(Copy);
                }
                else {
                    U->set(recompute(I, Before, Entry));
                }
            }
            continue;
        }
        if (I->isTerminator()) {
            DemoteRegToStack(*I, false, Entry->getFirstInsertionPt());
            continue;
        }
        Type *T = I->getType();
        Align A = DL.getPrefTypeAlign(T);
        auto *Slot = new AllocaInst(T, DL.getAllocaAddrSpace(), nullptr, A, I->getName() + ".setjmp",
                                    Entry->getFirstInsertionPt());
        BasicBlock::iterator After = isa<PHINode>(I) ? I->getParent()->getFirstInsertionPt()
                                                     : std::next(I->getIterator());
        new StoreInst(I, Slot, false, A, After);
        DenseMap<BasicBlock *, Instruction *> AtEnd;
        for (Use *U : Uses) {
            Instruction *Before = availableBefore(*U);
            if (isa<PHINode>(U->getUser())) {
                auto &Load = AtEnd[Before->getParent()];
                if (!Load)
                    Load = new LoadInst(T, Slot, I->getName() + ".reload", false, A, Before->getIterator());
                U->set(Load);
            }
            else {
                U->set(new LoadInst(T, Slot, I->getName() + ".reload", false, A, Before->getIterator()));
            }
        }
    }
    return PreservedAnalyses::none();
}
