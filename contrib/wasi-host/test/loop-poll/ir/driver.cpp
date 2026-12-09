// This file is a part of Julia. License is MIT: https://julialang.org/license

// Runs the pass that puts the polls of compiled loops in on wasm
// (src/wasm-loop-poll.cpp) on each function of one module, verifies the
// module and prints it:
//   driver [-julia-wasm-loop-poll=...] input.ll
#include "wasm-loop-poll.h"

#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/raw_ostream.h>

using namespace llvm;

static cl::opt<std::string> Input(cl::Positional, cl::Required, cl::desc("<input.ll>"));

int main(int argc, char **argv)
{
    cl::ParseCommandLineOptions(argc, argv);
    LLVMContext C;
    SMDiagnostic Err;
    std::unique_ptr<Module> M = parseIRFile(Input, Err, C);
    if (!M) {
        Err.print(argv[0], errs());
        return 2;
    }
    PassBuilder PB;
    LoopAnalysisManager LAM;
    FunctionAnalysisManager FAM;
    CGSCCAnalysisManager CGAM;
    ModuleAnalysisManager MAM;
    PB.registerModuleAnalyses(MAM);
    PB.registerCGSCCAnalyses(CGAM);
    PB.registerFunctionAnalyses(FAM);
    PB.registerLoopAnalyses(LAM);
    PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
    FunctionPassManager FPM;
    FPM.addPass(WasmLoopPollPass());
    ModulePassManager MPM;
    MPM.addPass(createModuleToFunctionPassAdaptor(std::move(FPM)));
    MPM.run(*M, MAM);
    if (verifyModule(*M, &errs()))
        return 1;
    M->print(outs(), nullptr);
    return 0;
}
