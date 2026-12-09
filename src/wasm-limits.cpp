// This file is a part of Julia. License is MIT: https://julialang.org/license

// How code generated for a WebAssembly target is measured against, and kept
// within, the limits of wasm-limits.h.

#include "llvm-version.h"
#include <llvm/BinaryFormat/Wasm.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DepthFirstIterator.h>
#include <llvm/ADT/PostOrderIterator.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Metadata.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/CodeExtractor.h>
#include <llvm/Transforms/Utils/Local.h>

#include "wasm-limits.h"

using namespace llvm;

uint64_t jl_wasm_function_body_size(const wasm::WasmFunction &F)
{
    return F.Size - F.CodeOffset;
}

// One per scalar and one per 64 bits of a wider integer or float, and one per
// element of an aggregate. Without SIMD, one per element of a vector, which the
// backend scalarizes. With SIMD, one per 128 bits of a vector: exact for the
// vectors of 8- to 64-bit lanes the backend splits or widens to v128 values, and
// fewer for vectors of other lanes, which it promotes, so a count compared with
// a limit never refuses what the backend accepts.
uint64_t jl_wasm_lowered_values(Type *T, bool simd128)
{
    if (T->isVoidTy())
        return 0;
    if (auto *ST = dyn_cast<StructType>(T)) {
        uint64_t n = 0;
        for (Type *E : ST->elements())
            n += jl_wasm_lowered_values(E, simd128);
        return n;
    }
    if (auto *AT = dyn_cast<ArrayType>(T))
        return AT->getNumElements() * jl_wasm_lowered_values(AT->getElementType(), simd128);
    if (auto *VT = dyn_cast<FixedVectorType>(T)) {
        Type *E = VT->getElementType();
        if (!simd128)
            return VT->getNumElements() * jl_wasm_lowered_values(E, simd128);
        uint64_t lane = E->isPointerTy() ? 32 : E->getPrimitiveSizeInBits().getFixedValue();
        return (VT->getNumElements() * lane + 127) / 128;
    }
    if (T->isPointerTy())
        return 1;
    uint64_t bits = T->getPrimitiveSizeInBits().getFixedValue();
    return bits <= 64 ? 1 : (bits + 63) / 64;
}

// A result of more than one value is returned through memory, at an address
// passed as one more parameter; the variable arguments of a variadic function
// are passed in memory, at an address passed as one more parameter; and a
// swiftcc function always takes a swiftself and a swifterror parameter, which
// the backend adds when the IR does not have them.
uint64_t jl_wasm_lowered_params(FunctionType *FT, bool swiftcc, bool has_swiftself, bool simd128)
{
    uint64_t n = 0;
    for (Type *P : FT->params())
        n += jl_wasm_lowered_values(P, simd128);
    if (jl_wasm_lowered_values(FT->getReturnType(), simd128) > 1)
        n += 1;
    if (FT->isVarArg())
        n += 1;
    if (swiftcc)
        n += has_swiftself ? 1 : 2;
    return n;
}

// The backend keeps each value it cannot leave on the operand stack in a local
// of its function. A function of more values than half the locals limit (each
// counted as the WebAssembly values it lowers to without SIMD; the other half is
// left for values the backend makes while lowering) keeps every value not used
// only by the instruction after it in its stack frame, in linear memory, at the
// cost of a store and a load per use. The loads are volatile: the backend would
// otherwise forward each stored value to them and keep it in a local after all.
// As in Reg2Mem, critical edges are split first, so the store of an invoke's
// result has a normal destination of its own, and values are demoted before the
// PHI nodes that use them, so no PHI node stores an invoke result in the block
// that computes it.
void jl_wasm_bound_locals(Function &F)
{
    uint64_t nvalues = 0;
    for (Argument &A : F.args())
        nvalues += jl_wasm_lowered_values(A.getType(), false);
    for (Instruction &I : instructions(F))
        nvalues += jl_wasm_lowered_values(I.getType(), false);
    if (nvalues <= JL_WASM_MAX_FUNCTION_LOCALS / 2)
        return;
    SplitAllCriticalEdges(F);
    SmallVector<PHINode*, 0> phis;
    SmallVector<Instruction*, 0> values;
    for (Instruction &I : instructions(F)) {
        if (auto *P = dyn_cast<PHINode>(&I)) {
            phis.push_back(P);
            continue;
        }
        if (I.getType()->isVoidTy() || I.getType()->isTokenTy() || isa<AllocaInst>(I) || I.isEHPad())
            continue;
        Instruction *next = I.getNextNode();
        if (!llvm::all_of(I.users(), [next](User *U) { return U == next; }))
            values.push_back(&I);
    }
    auto point = F.getEntryBlock().getFirstInsertionPt();
    for (Instruction *I : values)
        DemoteRegToStack(*I, /*VolatileLoads=*/true, point);
    for (PHINode *P : phis)
        DemotePHIToStack(P, point);
}

const char *jl_wasm_shrink_name(unsigned how)
{
    switch (how) {
    case JL_WASM_SHRINK_MINSIZE: return "minsize";
    case JL_WASM_SHRINK_OUTLINE: return "outline";
    case JL_WASM_SHRINK_SPLIT: return "split";
    default: return "none";
    }
}

static bool wasm_calls(const Instruction &I, StringRef name)
{
    auto *CB = dyn_cast<CallBase>(&I);
    Function *callee = CB ? CB->getCalledFunction() : nullptr;
    return callee && callee->getName() == name;
}

// The change in the number of handlers a task has entered that I makes:
// Julia code enters one with jl_enter_handler and leaves a constant number with
// jl_pop_handler or jl_pop_handler_noexcept (codegen.cpp, `:enter` and
// `:leave`). `known` is cleared if I leaves a count that is not a constant.
static int wasm_handler_delta(const Instruction &I, bool &known)
{
    auto *CB = dyn_cast<CallBase>(&I);
    Function *callee = CB ? CB->getCalledFunction() : nullptr;
    if (!callee)
        return 0;
    StringRef name = callee->getName();
    name.consume_front("i");
    if (name == "jl_enter_handler")
        return 1;
    if (name == "jl_pop_handler" || name == "jl_pop_handler_noexcept") {
        auto *n = dyn_cast<ConstantInt>(CB->getArgOperand(1));
        if (!n) {
            known = false;
            return 0;
        }
        return -(int)n->getSExtValue();
    }
    return 0;
}

static bool wasm_handler_call(const Instruction &I)
{
    bool known = true;
    if (wasm_handler_delta(I, known) != 0 || !known)
        return true;
    auto *CB = dyn_cast<CallBase>(&I);
    return CB && CB->hasFnAttr(Attribute::ReturnsTwice);
}

// The handlers entered at the start and end of each reachable block of F, and
// the fewest within it, counted from F's entry. `known` is false if a block is
// reached with different counts, or a count is not a constant: then no code
// that enters or leaves a handler is moved.
struct WasmHandlers {
    bool known = true;
    DenseMap<const BasicBlock*, int> in, out, low;
};

static WasmHandlers wasm_handler_depths(Function &F)
{
    WasmHandlers H;
    SmallVector<BasicBlock*, 0> work{&F.getEntryBlock()};
    H.in[&F.getEntryBlock()] = 0;
    while (!work.empty() && H.known) {
        BasicBlock *BB = work.pop_back_val();
        int d = H.in.lookup(BB), low = d;
        for (Instruction &I : *BB) {
            d += wasm_handler_delta(I, H.known);
            low = std::min(low, d);
        }
        H.out[BB] = d;
        H.low[BB] = low;
        for (BasicBlock *S : successors(BB)) {
            auto [it, inserted] = H.in.try_emplace(S, d);
            if (inserted)
                work.push_back(S);
            else if (it->second != d)
                H.known = false;
        }
    }
    return H;
}

// Whether `blocks`, entered only at `head`, keeps every handler in the frame that
// enters it when moved into a function of its own: it leaves no handler it did
// not enter, and leaves by every exit and return with the handlers it was
// entered with, so a handler it enters is left before the function returns.
// A longjmp to a handler it enters then lands in its own frame, while that frame
// is live, and a longjmp to a handler entered outside it unwinds the whole
// call into the region from the caller's frame, as from any call. Values a
// catch reads are either defined before the handler was entered, so not changed
// by the region after it is called, or kept in memory, which it reaches
// through pointers (Julia keeps variables assigned in a `try` and read in its
// `catch` in volatile slots).
static bool wasm_region_keeps_handlers(const WasmHandlers &H, BasicBlock *head, ArrayRef<BasicBlock*> blocks)
{
    if (!H.known) {
        for (BasicBlock *BB : blocks)
            for (Instruction &I : *BB)
                if (wasm_handler_call(I))
                    return false;
        return true;
    }
    SmallPtrSet<BasicBlock*, 16> inside(blocks.begin(), blocks.end());
    int d = H.in.lookup(head);
    for (BasicBlock *BB : blocks) {
        if (H.low.lookup(BB) < d)
            return false;
        int out = H.out.lookup(BB);
        if (isa<ReturnInst>(BB->getTerminator()) && out != d)
            return false;
        for (BasicBlock *S : successors(BB))
            if (!inside.count(S) && out != d)
                return false;
    }
    return true;
}

// A block whose code must stay in its function: the linear-stack check, which
// comes before any write to the function's linear frame (codegen.cpp), an
// exception pad, a dynamic alloca or a musttail call.
static bool wasm_block_pinned(const BasicBlock &BB)
{
    if (BB.isEHPad() || BB.hasAddressTaken())
        return true;
    for (const Instruction &I : BB) {
        if (isa<AllocaInst>(I) || I.isEHPad() || wasm_calls(I, "jl_wasm_stack_check"))
            return true;
        if (auto *CB = dyn_cast<CallBase>(&I))
            if (CB->isMustTailCall())
                return true;
    }
    return false;
}

// The linear-stack check of F, if it has one: a call in its entry block.
static Function *wasm_stack_check(Function &F)
{
    for (Instruction &I : F.getEntryBlock())
        if (wasm_calls(I, "jl_wasm_stack_check"))
            return cast<CallBase>(I).getCalledFunction();
    return nullptr;
}

static Function *wasm_outline(Function &F, ArrayRef<BasicBlock*> blocks, const CodeExtractorAnalysisCache &CEAC)
{
    Function *check = wasm_stack_check(F);
    // Inputs and outputs travel in one record, so a helper has few parameters.
    CodeExtractor CE(blocks, nullptr, /*AggregateArgs=*/true, nullptr, nullptr, nullptr,
                     /*AllowVarArgs=*/false, /*AllowAlloca=*/false, nullptr, {}, "wasm_part");
    if (!CE.isEligible())
        return nullptr;
    Function *G = CE.extractCodeRegion(CEAC);
    if (!G)
        return nullptr;
    G->addFnAttr(Attribute::NoInline);
    G->removeFnAttr(Attribute::AlwaysInline);
    G->setMetadata(jl_wasm_part_md, MDNode::get(G->getContext(), {}));
    // Moving code out may leave the helper with more values than the engines
    // allow locals, as it may the function it came from.
    jl_wasm_bound_locals(*G);
    if (check) {
        // The helper checks its own linear frame, as F does: it may spill to
        // it or keep allocas there. The check may throw (at a poll), so
        // neither the helper nor its call is marked as not unwinding.
        BasicBlock &entry = G->getEntryBlock();
        CallInst::Create(check, {}, "", entry.getFirstNonPHIOrDbgOrAlloca());
        G->removeFnAttr(Attribute::NoUnwind);
        for (User *U : G->users())
            if (auto *CB = dyn_cast<CallBase>(U))
                CB->removeFnAttr(Attribute::NoUnwind);
    }
    return G;
}

// The parts of F moved out are chosen by their instruction counts, taking the
// ratio of F's instructions to its body's bytes as the bytes an instruction
// takes. That is only an estimate: the bytes an instruction lowers to vary,
// and moving code changes what is spilled and kept. The body sizes are
// measured again after each round (aotcompile.cpp), and F keeps at most `keep`
// instructions where it can, and no helper gets more than `most`.
static void wasm_shrink_budget(Function &F, uint64_t size, uint64_t limit, uint64_t &total, uint64_t &keep, uint64_t &most)
{
    total = 0;
    for (const BasicBlock &BB : F)
        total += BB.size();
    double per_byte = (double)total / (double)std::max<uint64_t>(size, 1);
    keep = (uint64_t)(per_byte * (limit * 0.75));
    most = std::max<uint64_t>((uint64_t)(per_byte * (limit * 0.5)), 2);
}

// Moves dominator subtrees (single-entry regions) of F into helpers, the
// largest that fit a helper first, until F is within its budget. A subtree is
// moved only if it keeps its handlers (wasm_region_keeps_handlers); otherwise
// its own subtrees are considered.
static bool wasm_outline_regions(Function &F, uint64_t size, uint64_t limit, SmallVectorImpl<Function*> &helpers)
{
    uint64_t total, keep, most;
    wasm_shrink_budget(F, size, limit, total, keep, most);
    if (total <= keep)
        return false;
    const uint64_t least = 16;
    DominatorTree DT(F);
    WasmHandlers H = wasm_handler_depths(F);
    DenseMap<BasicBlock*, uint64_t> weight;
    DenseMap<BasicBlock*, bool> movable;
    for (auto *N : post_order(DT.getRootNode())) {
        BasicBlock *BB = N->getBlock();
        uint64_t w = BB->size();
        bool ok = !wasm_block_pinned(*BB);
        for (auto *C : N->children()) {
            w += weight[C->getBlock()];
            ok &= movable[C->getBlock()];
        }
        weight[BB] = w;
        movable[BB] = ok;
    }
    SmallVector<std::pair<BasicBlock*, SmallVector<BasicBlock*, 0>>, 0> candidates;
    SmallVector<DomTreeNode*, 0> work(DT.getRootNode()->begin(), DT.getRootNode()->end());
    while (!work.empty()) {
        DomTreeNode *N = work.pop_back_val();
        BasicBlock *BB = N->getBlock();
        if (movable[BB] && weight[BB] <= most) {
            if (weight[BB] < least)
                continue;
            SmallVector<BasicBlock*, 0> blocks;
            for (auto *M : depth_first(N))
                blocks.push_back(M->getBlock());
            if (wasm_region_keeps_handlers(H, BB, blocks)) {
                candidates.push_back({BB, std::move(blocks)});
                continue;
            }
        }
        work.append(N->begin(), N->end());
    }
    llvm::stable_sort(candidates, [&](const auto &A, const auto &B) { return weight[A.first] > weight[B.first]; });
    // The regions are disjoint subtrees, so extracting one leaves the others intact.
    CodeExtractorAnalysisCache CEAC(F);
    uint64_t moved = 0;
    bool changed = false;
    for (auto &[head, blocks] : candidates) {
        if (total - moved <= keep)
            break;
        if (Function *G = wasm_outline(F, blocks, CEAC)) {
            helpers.push_back(G);
            moved += weight[head];
            changed = true;
        }
    }
    return changed;
}

// Cuts each block of F longer than half a helper into pieces and moves every
// piece that ends by branching to the next, and keeps its handlers, into a
// helper. The entry block is cut after its allocas and the linear-stack
// check, which stay in F.
static bool wasm_split_blocks(Function &F, uint64_t size, uint64_t limit, SmallVectorImpl<Function*> &helpers)
{
    uint64_t total, keep, most;
    wasm_shrink_budget(F, size, limit, total, keep, most);
    uint64_t piece = std::max<uint64_t>(most / 2, 16);
    SmallVector<BasicBlock*, 0> pieces;
    SmallVector<BasicBlock*, 0> longest;
    for (BasicBlock &BB : F)
        if (!BB.isEHPad() && BB.size() > piece)
            longest.push_back(&BB);
    for (BasicBlock *BB : longest) {
        BasicBlock *rest = BB;
        if (rest->isEntryBlock()) {
            auto at = rest->begin();
            while (isa<AllocaInst>(*at))
                ++at;
            for (auto I = at; I != rest->end(); ++I)
                if (wasm_calls(*I, "jl_wasm_stack_check"))
                    at = std::next(I);
            rest = SplitBlock(rest, at);
        }
        else if (isa<PHINode>(rest->front())) {
            rest = SplitBlock(rest, rest->getFirstNonPHIIt());
        }
        while (rest->size() > piece) {
            auto at = rest->begin();
            std::advance(at, piece);
            BasicBlock *next = SplitBlock(rest, at);
            pieces.push_back(rest);
            rest = next;
        }
    }
    WasmHandlers H = wasm_handler_depths(F);
    CodeExtractorAnalysisCache CEAC(F);
    bool changed = false;
    for (BasicBlock *BB : pieces) {
        if (wasm_block_pinned(*BB) || !wasm_region_keeps_handlers(H, BB, {BB}))
            continue;
        if (Function *G = wasm_outline(F, {BB}, CEAC)) {
            helpers.push_back(G);
            changed = true;
        }
    }
    return changed;
}

bool jl_wasm_shrink_function(Function &F, unsigned how, uint64_t size, uint64_t limit, SmallVectorImpl<Function*> &helpers)
{
    switch (how) {
    case JL_WASM_SHRINK_MINSIZE:
        if (F.hasMinSize())
            return false;
        F.addFnAttr(Attribute::MinSize);
        F.addFnAttr(Attribute::OptimizeForSize);
        return true;
    case JL_WASM_SHRINK_OUTLINE:
        return wasm_outline_regions(F, size, limit, helpers);
    case JL_WASM_SHRINK_SPLIT:
        return wasm_split_blocks(F, size, limit, helpers);
    default:
        return false;
    }
}
