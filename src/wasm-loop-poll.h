// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_WASM_LOOP_POLL_H
#define JL_WASM_LOOP_POLL_H

#include <llvm/IR/PassManager.h>

// Puts the polls of compiled loops on wasm (wasm-loop-poll.cpp).
struct WasmLoopPollPass : llvm::PassInfoMixin<WasmLoopPollPass> {
    llvm::PreservedAnalyses run(llvm::Function &F, llvm::FunctionAnalysisManager &AM);
    static bool isRequired() { return true; }
};

#endif
