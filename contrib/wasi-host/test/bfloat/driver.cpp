// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "wasm-bfloat.h"
#include <llvm/IR/Verifier.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/Support/SourceMgr.h>

using namespace llvm;

int main()
{
    LLVMContext context;
    SMDiagnostic error;
    auto module = parseIRFile("-", error, context);
    if (!module) {
        error.print("bfloat", errs());
        return 1;
    }
    if (verifyModule(*module, &errs()))
        return 1;
    ModuleAnalysisManager am;
    WasmBFloatABIPass().run(*module, am);
    if (verifyModule(*module, &errs()))
        return 1;
    module->print(outs(), nullptr);
    return 0;
}
