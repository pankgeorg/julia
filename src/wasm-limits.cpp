// This file is a part of Julia. License is MIT: https://julialang.org/license

// How code generated for a WebAssembly target is measured against, and kept
// within, the limits of wasm-limits.h.

#include "llvm-version.h"
#include <llvm/BinaryFormat/Wasm.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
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
