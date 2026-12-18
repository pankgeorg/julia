// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_WASM_SETJMP_H
#define JL_WASM_SETJMP_H

#include <llvm/IR/PassManager.h>

// Keeps the values of a function with setjmp that live across a return of
// setjmp in memory before WebAssembly's setjmp lowering (wasm-setjmp.cpp).
struct WasmSetjmpValuesPass : llvm::PassInfoMixin<WasmSetjmpValuesPass> {
    llvm::PreservedAnalyses run(llvm::Function &F, llvm::FunctionAnalysisManager &AM);
    static bool isRequired() { return true; }
};

#endif
