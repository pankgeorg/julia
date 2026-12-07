// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_AOTCOMPILE_H
#define JL_AOTCOMPILE_H

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/SmallVector.h>

namespace llvm {
class Module;
class TargetMachine;
}

struct AOTOutputs {
    llvm::SmallVector<char, 0> unopt, opt, obj, asm_;
};

void jl_init_llvm_codegen_options(int debug_level, unsigned fp_convert_bits,
                                 llvm::ArrayRef<const char *> args, const char *env);
AOTOutputs emitImageMember(llvm::Module &M, llvm::TargetMachine &TM, int optlevel,
                           bool bitcode, bool object, bool assembly);

#endif
