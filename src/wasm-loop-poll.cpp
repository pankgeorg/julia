// This file is a part of Julia. License is MIT: https://julialang.org/license

// A wasm module gets no signals: the runtime takes an interrupt, and lets the
// host's event loop run, only when compiled code polls (signals-wasi.c). Each
// call polls through the stack check at its entry (task.c), and each cycle of
// the control flow polls on its backward edges: it counts down
// jl_wasm_loop_budget and calls jl_wasm_loop_poll when that goes below zero.
//
// The polls are put in once the loops are optimized and vectorized, so they
// keep no loop from being deleted, evaluated in closed form, unrolled or
// vectorized; on wasm that is after the GC intrinsics are lowered
// (pipeline.cpp), so the values live across a poll have no roots there.
// The poll's returning and throwing paths neither allocate nor collect.
// After InterruptException, the function runs again only in a handler, whose
// values are rooted at its entry. Fatal shutdown discards the current GC
// frames before running exit hooks and never returns to the function.
//
// Invariants:
// - Every cycle of a function's control flow has a backward edge that polls,
//   except a natural loop nest without calls whose instructions executed per
//   entry are bounded by PollFreeWork: that runs like straight-line code, and
//   whatever encloses it polls.
// - A loop that makes no call and contains no loop that polls keeps the budget
//   in a register: loaded on entry, counted down on its backward edges,
//   reloaded after a poll, and stored at each exit. Nothing else changes the
//   budget while such a loop runs. Its poll is in an enclosing cycle of its
//   own, so that the loop stays free of calls.
// - A loop whose own blocks already call jl_wasm_loop_poll was given its polls
//   elsewhere and is left as it is; the other loops of its function are not.
// - A poll on a backward edge that can be split goes on a block of its own on
//   the edge. When the edge leaves an invoke, the poll is an invoke that
//   unwinds where that one does. A poll on an edge that cannot be split goes
//   at the head of its destination, once for all such edges into it; an edge
//   into a funclet pad, which Julia's code does not have, gets none.
// - A function that polls keeps its frame record (codegen.cpp), which names it
//   in the backtrace of an interrupt raised at a poll.

#include "llvm-version.h"
#include "wasm-loop-poll.h"

#include <llvm/ADT/DenseMap.h>
#include <llvm/Analysis/AssumptionCache.h>
#include <llvm/Analysis/CFG.h>
#include <llvm/Analysis/DomTreeUpdater.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/ScalarEvolution.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/LoopSimplify.h>

using namespace llvm;

namespace {

enum class PollForm { None, Memory, Register };

// `none` emits no polls, and `memory` keeps the budget in memory in every
// loop; both are for measuring what the polls cost.
cl::opt<PollForm> PollFormOption(
    "julia-wasm-loop-poll", cl::Hidden, cl::init(PollForm::Register),
    cl::desc("How compiled loops poll on wasm"),
    cl::values(clEnumValN(PollForm::None, "none", "no polls"),
               clEnumValN(PollForm::Memory, "memory", "the budget in memory"),
               clEnumValN(PollForm::Register, "register", "the budget in a register where possible")));

// A loop nest that runs at most this many instructions per entry does not
// poll. The budget's least quota (signals-wasi.c) is 64 counts per poll, and a
// poll is due every millisecond: up to 4096 instructions per count keeps 64
// counts well under that at any engine speed above about 0.3 instructions per
// nanosecond.
constexpr uint64_t PollFreeWork = 4096;
constexpr uint64_t Unbounded = UINT64_MAX;

uint64_t mulSat(uint64_t a, uint64_t b)
{
    if (a == 0 || b == 0)
        return 0;
    return a > Unbounded / b ? Unbounded : a * b;
}

uint64_t addSat(uint64_t a, uint64_t b)
{
    return a > Unbounded - b ? Unbounded : a + b;
}

// Whether `I` transfers control to code whose length is not known here.
bool isCall(const Instruction &I)
{
    auto *CB = dyn_cast<CallBase>(&I);
    if (!CB)
        return false;
    if (auto *MI = dyn_cast<MemIntrinsic>(CB))
        return !isa<ConstantInt>(MI->getLength());
    return !isa<IntrinsicInst>(CB);
}

struct LoopFacts {
    bool calls = false;      // a call, or a cycle that is not a natural loop, in the nest
    uint64_t work = 0;       // instructions per entry of the nest, or Unbounded
    bool polls = false;
    bool inRegister = false;
};

// A poll: before `At`, as an invoke unwinding as `Like` does if that is set.
struct PollPoint {
    Instruction *At;
    InvokeInst *Like;
};

struct Poller {
    Function &F;
    DominatorTree &DT;
    LoopInfo &LI;
    ScalarEvolution &SE;
    AssumptionCache &AC;
    DomTreeUpdater DTU;
    Type *T_int32;
    GlobalVariable *Budget = nullptr;
    FunctionCallee Poll;
    const Function *Existing;
    MDNode *Unlikely = nullptr;
    DenseMap<const Loop*, LoopFacts> Facts;

    Poller(Function &F, DominatorTree &DT, LoopInfo &LI, ScalarEvolution &SE, AssumptionCache &AC)
        : F(F), DT(DT), LI(LI), SE(SE), AC(AC), DTU(DT, DomTreeUpdater::UpdateStrategy::Eager),
          T_int32(Type::getInt32Ty(F.getContext())),
          Existing(F.getParent()->getFunction("jl_wasm_loop_poll"))
    {
    }

    void declare()
    {
        Module &M = *F.getParent();
        LLVMContext &C = M.getContext();
        Budget = cast<GlobalVariable>(M.getOrInsertGlobal("jl_wasm_loop_budget", T_int32));
        if (!Budget->getAlign())
            Budget->setAlignment(Align(4));
        Poll = M.getOrInsertFunction("jl_wasm_loop_poll", FunctionType::get(Type::getVoidTy(C), false));
        if (auto *P = dyn_cast<Function>(Poll.getCallee()))
            P->addFnAttr(Attribute::Cold);
        Unlikely = MDBuilder(C).createUnlikelyBranchWeights();
    }

    LoopFacts study(const Loop *L, const SmallPtrSetImpl<const Loop*> &irregular)
    {
        LoopFacts facts;
        facts.calls = irregular.count(L) != 0;
        uint64_t body = 0;
        bool polled = false;
        for (const BasicBlock *BB : L->blocks()) {
            if (LI.getLoopFor(BB) != L)
                continue;
            for (const Instruction &I : *BB) {
                body++;
                facts.calls |= isCall(I);
                if (auto *CB = dyn_cast<CallBase>(&I))
                    polled |= Existing && CB->getCalledOperand() == Existing;
            }
        }
        bool inner_polls = false;
        for (const Loop *Sub : *L) {
            LoopFacts sub = study(Sub, irregular);
            facts.calls |= sub.calls;
            inner_polls |= sub.polls;
            body = addSat(body, sub.work);
        }
        unsigned trips = SE.getSmallConstantMaxTripCount(const_cast<Loop*>(L));
        facts.work = facts.calls || trips == 0 ? Unbounded : mulSat(trips, body);
        facts.polls = !polled && facts.work > PollFreeWork;
        facts.inRegister = facts.polls && !facts.calls && !inner_polls &&
                           PollFormOption == PollForm::Register;
        Facts[L] = facts;
        return facts;
    }

    // Whether the edge From -> To can be given a block of its own.
    static bool splittable(BasicBlock *From, BasicBlock *To)
    {
        Instruction *T = From->getTerminator();
        if (isa<UncondBrInst, CondBrInst, SwitchInst>(T))
            return true;
        auto *II = dyn_cast<InvokeInst>(T);
        return II && II->getNormalDest() == To && II->getUnwindDest() != To;
    }

    // The points where the backward edges `Edges` poll. Every edge is split
    // before any poll is put in, so that no poll moves a terminator whose
    // edges are still to be split.
    SmallVector<PollPoint, 8> pollPoints(ArrayRef<std::pair<BasicBlock*, BasicBlock*>> Edges)
    {
        SmallVector<PollPoint, 8> Points;
        SmallPtrSet<BasicBlock*, 4> Heads;
        for (auto &E : Edges) {
            BasicBlock *From = E.first, *To = E.second;
            if (splittable(From, To)) {
                auto *Like = dyn_cast<InvokeInst>(From->getTerminator());
                BasicBlock *Edge = SplitEdge(From, To, &DT, &LI);
                Points.push_back({Edge->getTerminator(), Like});
            }
            else if (Heads.insert(To).second && (!To->isEHPad() || To->isLandingPad())) {
                Points.push_back({&*To->getFirstInsertionPt(), nullptr});
            }
        }
        return Points;
    }

    // `budget -= 1; if (budget < 0) jl_wasm_loop_poll()` before `At`.
    void pollInMemory(PollPoint P)
    {
        Instruction *At = P.At;
        IRBuilder<> B(At);
        Value *Left = B.CreateAlignedLoad(T_int32, Budget, Align(4), "loop_budget");
        Left = B.CreateSub(Left, ConstantInt::get(T_int32, 1));
        B.CreateAlignedStore(Left, Budget, Align(4));
        Value *Out = B.CreateICmpSLT(Left, ConstantInt::get(T_int32, 0));
        Instruction *Then = SplitBlockAndInsertIfThen(Out, At, false, Unlikely, &DTU, &LI);
        if (!P.Like) {
            IRBuilder<> C(Then);
            C.CreateCall(Poll)->setDebugLoc(At->getDebugLoc());
            return;
        }
        BasicBlock *ThenBB = Then->getParent(), *Tail = Then->getSuccessor(0);
        BasicBlock *Unwind = P.Like->getUnwindDest();
        SmallVector<OperandBundleDef, 1> Bundles;
        if (auto Funclet = P.Like->getOperandBundle(LLVMContext::OB_funclet))
            Bundles.emplace_back(*Funclet);
        InvokeInst *II = InvokeInst::Create(Poll, Tail, Unwind, {}, Bundles, "", Then->getIterator());
        II->setDebugLoc(At->getDebugLoc());
        Then->eraseFromParent();
        BasicBlock *Origin = P.Like->getParent();
        for (PHINode &Phi : Unwind->phis())
            Phi.addIncoming(Phi.getIncomingValueForBlock(Origin), ThenBB);
        DTU.applyUpdates({{DominatorTree::Insert, ThenBB, Unwind}});
    }

    struct InRegister {
        BasicBlock *Preheader;
        BasicBlock *Header;
        SmallVector<Instruction*, 4> Points;  // the branch on each backward edge
        SmallVector<BasicBlock*, 4> Exits;
    };

    // Puts the loop in the shape the register form needs, while the loop
    // analyses still hold.
    bool prepareInRegister(Loop *L, InRegister &R)
    {
        simplifyLoop(L, &DT, &LI, &SE, &AC, nullptr, false);
        R.Header = L->getHeader();
        R.Preheader = L->getLoopPreheader();
        SmallVector<BasicBlock*, 4> Latches;
        L->getLoopLatches(Latches);
        if (!R.Preheader || !L->hasDedicatedExits())
            return false;
        for (BasicBlock *Latch : Latches) {
            Instruction *T = Latch->getTerminator();
            if (!isa<UncondBrInst, CondBrInst, SwitchInst>(T))
                return false;
        }
        L->getUniqueExitBlocks(R.Exits);
        for (BasicBlock *Latch : Latches)
            R.Points.push_back(SplitEdge(Latch, R.Header, &DT, &LI)->getTerminator());
        return true;
    }

    // The loop keeps counting in a register, and polling leaves it: the poll
    // goes back to a header of its own before the loop's, so that the loop
    // itself makes no call and the engine needs not keep its values in memory
    // across one. Changes the control flow without updating the analyses.
    void pollInRegister(InRegister &R)
    {
        LLVMContext &C = F.getContext();
        BasicBlock *Header = R.Header, *Preheader = R.Preheader;
        BasicBlock *Outer = BasicBlock::Create(C, "loop_poll", &F, Header);
        Preheader->getTerminator()->replaceSuccessorWith(Header, Outer);
        UncondBrInst::Create(Header, Outer)->setDebugLoc(Header->getTerminator()->getDebugLoc());
        SmallVector<std::pair<PHINode*, PHINode*>, 8> Carried;
        for (PHINode &Phi : Header->phis()) {
            int Idx = Phi.getBasicBlockIndex(Preheader);
            PHINode *Into = PHINode::Create(Phi.getType(), R.Points.size() + 1, Phi.getName());
            Into->insertInto(Outer, Outer->getFirstNonPHIIt());
            Into->addIncoming(Phi.getIncomingValue(Idx), Preheader);
            Phi.setIncomingBlock(Idx, Outer);
            Phi.setIncomingValue(Idx, Into);
            Carried.push_back({&Phi, Into});
        }
        IRBuilder<> B(Preheader->getTerminator());
        Value *Entry = B.CreateAlignedLoad(T_int32, Budget, Align(4), "loop_budget");
        PHINode *Polled = PHINode::Create(T_int32, R.Points.size() + 1, "loop_budget");
        Polled->insertInto(Outer, Outer->getFirstNonPHIIt());
        Polled->addIncoming(Entry, Preheader);
        PHINode *Left = PHINode::Create(T_int32, R.Points.size() + 1, "loop_budget");
        Left->insertBefore(Header->begin());
        Left->addIncoming(Polled, Outer);
        for (Instruction *At : R.Points) {
            BasicBlock *Count = At->getParent();
            BasicBlock *Then = BasicBlock::Create(C, "loop_poll", &F, Count->getNextNode());
            IRBuilder<> P(Then);
            P.SetCurrentDebugLocation(At->getDebugLoc());
            P.CreateCall(Poll);
            Polled->addIncoming(P.CreateAlignedLoad(T_int32, Budget, Align(4), "loop_budget"), Then);
            P.CreateBr(Outer);
            for (auto &Phi : Carried)
                Phi.second->addIncoming(Phi.first->getIncomingValueForBlock(Count), Then);
            IRBuilder<> Back(At);
            Value *Next = Back.CreateSub(Left, ConstantInt::get(T_int32, 1));
            Value *Out = Back.CreateICmpSLT(Next, ConstantInt::get(T_int32, 0));
            Back.CreateCondBr(Out, Then, Header, Unlikely);
            Left->addIncoming(Next, Count);
            At->eraseFromParent();
        }
        for (BasicBlock *Exit : R.Exits) {
            IRBuilder<> E(Exit, Exit->getFirstInsertionPt());
            E.CreateAlignedStore(Left, Budget, Align(4));
        }
    }

    bool run()
    {
        SmallVector<std::pair<const BasicBlock*, const BasicBlock*>, 8> Backedges;
        FindFunctionBackedges(F, Backedges);
        if (Backedges.empty())
            return false;
        // backward edges that do not close a natural loop, and the loops they lie in
        SmallVector<std::pair<BasicBlock*, BasicBlock*>, 4> Irregular;
        SmallPtrSet<const Loop*, 4> IrregularLoops;
        for (auto &E : Backedges) {
            const Loop *L = LI.getLoopFor(E.second);
            if (L && L->getHeader() == E.second && L->contains(E.first))
                continue;
            Irregular.push_back({const_cast<BasicBlock*>(E.first), const_cast<BasicBlock*>(E.second)});
            for (const BasicBlock *End : {E.first, E.second})
                for (const Loop *In = LI.getLoopFor(End); In; In = In->getParentLoop())
                    IrregularLoops.insert(In);
        }
        for (const Loop *L : LI)
            study(L, IrregularLoops);
        SmallVector<Loop*, 8> Polled;
        for (Loop *L : LI.getLoopsInPreorder())
            if (Facts[L].polls)
                Polled.push_back(L);
        if (Polled.empty() && Irregular.empty())
            return false;
        declare();
        // Simplifying a loop for the register form may split edges into and
        // out of it: the latches of the other loops are taken afterwards, and
        // no irregular backward edge enters or leaves it. Loops in the register
        // form neither nest nor contain another loop's poll, and they are
        // rebuilt last, once nothing needs the analyses.
        SmallVector<std::pair<BasicBlock*, BasicBlock*>, 8> InMemory(Irregular.begin(), Irregular.end());
        SmallVector<Loop*, 8> Remaining;
        SmallVector<InRegister, 4> Registers;
        for (Loop *L : Polled) {
            InRegister R;
            if (Facts[L].inRegister && prepareInRegister(L, R))
                Registers.push_back(std::move(R));
            else
                Remaining.push_back(L);
        }
        for (Loop *L : Remaining) {
            SmallVector<BasicBlock*, 4> Latches;
            L->getLoopLatches(Latches);
            for (BasicBlock *Latch : Latches)
                InMemory.push_back({Latch, L->getHeader()});
        }
        for (PollPoint P : pollPoints(InMemory))
            pollInMemory(P);
        for (InRegister &R : Registers)
            pollInRegister(R);
        return true;
    }
};

// A function compiled from a CodeInstance links a record into the task's
// chain of frames while it runs (codegen.cpp), which names it in a backtrace.
// The optimizer removes the record from a function that makes no call; a
// function that polls gets it back, since an interrupt raised at a poll takes
// its backtrace from the records. Without calls the function has no GC frame,
// so the record is linked right after the stack check and unlinked at each
// return.
void restoreFrameRecord(Function &F)
{
    MDNode *MD = F.getMetadata("julia.wasm_frame_record");
    if (!MD || MD->getNumOperands() != 3)
        return;
    BasicBlock &Entry = F.getEntryBlock();
    Instruction *At = &*Entry.getFirstNonPHIOrDbgOrAlloca();
    for (Instruction &I : Entry) {
        if (I.getMetadata("julia.wasm_frame"))
            return;
        if (auto *CB = dyn_cast<CallBase>(&I)) {
            if (CB->getCalledFunction() && CB->getCalledFunction()->getName() == "jl_wasm_stack_check")
                At = CB->getNextNode();
        }
    }
    Argument *GCStack = nullptr;
    for (Argument &A : F.args())
        if (A.hasAttribute("gcstack"))
            GCStack = &A;
    auto *Ref = dyn_cast_or_null<ValueAsMetadata>(MD->getOperand(0).get());
    auto *How = dyn_cast_or_null<MDString>(MD->getOperand(1).get());
    auto *Tag = mdconst::dyn_extract_or_null<ConstantInt>(MD->getOperand(2));
    if (!GCStack || !Ref || !How || !Tag)
        return;
    for (BasicBlock &BB : F)
        for (Instruction &I : BB)
            if (auto *CI = dyn_cast<CallInst>(&I); CI && CI->isMustTailCall())
                return;
    LLVMContext &C = F.getContext();
    const DataLayout &DL = F.getParent()->getDataLayout();
    Type *T_size = Tag->getType();
    Type *T_ptr = PointerType::get(C, 0);
    Align A(DL.getTypeAllocSize(T_size));
    IRBuilder<> B(&Entry, Entry.begin());
    AllocaInst *Rec = B.CreateAlloca(ArrayType::get(T_size, 4), DL.getAllocaAddrSpace(), nullptr, "wasm_frame");
    Rec->setAlignment(A);
    Rec->setMetadata("julia.wasm_frame", MDNode::get(C, {}));
    B.SetInsertPoint(At);
    auto Slot = [&](unsigned i) { return B.CreateConstInBoundsGEP1_32(T_size, Rec, i); };
    B.CreateAlignedStore(ConstantInt::get(T_size, (1 << 1) | 1), Slot(0), A);
    B.CreateAlignedStore(Tag, Slot(1), A);
    Value *Prev = B.CreateAlignedLoad(T_ptr, GCStack, A, "wasm_frame_prev");
    B.CreateAlignedStore(Prev, Slot(2), A);
    Value *Code = Ref->getValue();
    if (How->getString() == "load")
        Code = B.CreateAlignedLoad(T_ptr, Code, A);
    B.CreateAlignedStore(Code, Slot(3), A);
    B.CreateAlignedStore(Slot(1), GCStack, A);
    for (BasicBlock &BB : F)
        if (auto *Ret = dyn_cast<ReturnInst>(BB.getTerminator()))
            IRBuilder<>(Ret).CreateAlignedStore(Prev, GCStack, A);
}

// A record linked into the chain holds its fields. The main pipeline may delete
// their stores while it keeps the link, where the function's only calls
// allocate: `julia.gc_alloc_obj` is declared to read only memory its arguments
// reach (codegen.cpp), and they cannot reach the record, which no other code
// the optimizer sees reads. Each link not preceded in its block by all four
// fields gets them stored again right before it. A link is the one store of
// the address of the record's header word: its destination is the head of the
// chain, however the function reached it (an argument, or a call to the
// getter).
bool completeFrameRecord(Function &F)
{
    MDNode *MD = F.getMetadata("julia.wasm_frame_record");
    if (!MD || MD->getNumOperands() != 3)
        return false;
    AllocaInst *Rec = nullptr;
    for (Instruction &I : F.getEntryBlock()) {
        if (auto *AI = dyn_cast<AllocaInst>(&I); AI && AI->getMetadata("julia.wasm_frame")) {
            Rec = AI;
            break;
        }
    }
    auto *Ref = dyn_cast_or_null<ValueAsMetadata>(MD->getOperand(0).get());
    auto *How = dyn_cast_or_null<MDString>(MD->getOperand(1).get());
    auto *Tag = mdconst::dyn_extract_or_null<ConstantInt>(MD->getOperand(2));
    if (!Rec || !Ref || !How || !Tag)
        return false;
    const DataLayout &DL = F.getParent()->getDataLayout();
    Type *T_size = Tag->getType();
    uint64_t Word = DL.getTypeAllocSize(T_size);
    auto SlotOf = [&](Value *P) -> int64_t {
        if (!P->getType()->isPointerTy())
            return -1;
        APInt Offset(DL.getIndexTypeSizeInBits(P->getType()), 0);
        if (P->stripAndAccumulateConstantOffsets(DL, Offset, true) != Rec || Offset.urem(Word) != 0)
            return -1;
        return Offset.getSExtValue() / (int64_t)Word;
    };
    SmallVector<StoreInst*, 4> Links;
    for (BasicBlock &BB : F) {
        unsigned Stored = 0;
        for (Instruction &I : BB) {
            auto *SI = dyn_cast<StoreInst>(&I);
            if (!SI)
                continue;
            int64_t Slot = SlotOf(SI->getPointerOperand());
            if (Slot >= 0 && Slot < 4)
                Stored |= 1u << Slot;
            else if (Slot < 0 && SlotOf(SI->getValueOperand()) == 1 && Stored != 0xf)
                Links.push_back(SI);
        }
    }
    if (Links.empty())
        return false;
    Type *T_ptr = PointerType::get(F.getContext(), 0);
    Align A(Word);
    for (StoreInst *Link : Links) {
        IRBuilder<> B(Link);
        auto Slot = [&](unsigned i) { return B.CreateConstInBoundsGEP1_32(T_size, Rec, i); };
        B.CreateAlignedStore(ConstantInt::get(T_size, (1 << 1) | 1), Slot(0), A);
        B.CreateAlignedStore(Tag, Slot(1), A);
        Value *Prev = B.CreateAlignedLoad(T_ptr, Link->getPointerOperand(), A, "wasm_frame_prev");
        B.CreateAlignedStore(Prev, Slot(2), A);
        Value *Code = Ref->getValue();
        if (How->getString() == "load")
            Code = B.CreateAlignedLoad(T_ptr, Code, A);
        B.CreateAlignedStore(Code, Slot(3), A);
    }
    return true;
}

} // namespace

PreservedAnalyses WasmLoopPollPass::run(Function &F, FunctionAnalysisManager &AM)
{
    if (F.isDeclaration())
        return PreservedAnalyses::all();
    bool Polled = false;
    if (PollFormOption != PollForm::None) {
        Poller P(F, AM.getResult<DominatorTreeAnalysis>(F), AM.getResult<LoopAnalysis>(F),
                 AM.getResult<ScalarEvolutionAnalysis>(F), AM.getResult<AssumptionAnalysis>(F));
        Polled = P.run();
        if (Polled)
            restoreFrameRecord(F);
    }
    bool Completed = completeFrameRecord(F);
    if (Polled)
        return PreservedAnalyses::none();
    if (!Completed)
        return PreservedAnalyses::all();
    PreservedAnalyses PA;
    PA.preserveSet<CFGAnalyses>();
    return PA;
}
