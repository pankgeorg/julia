// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_AOTCOMPILE_H
#define JL_AOTCOMPILE_H

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/Error.h>

namespace llvm {
class Module;
class TargetMachine;
class TargetOptions;
class Triple;
}

struct AOTOutputs {
    llvm::SmallVector<char, 0> unopt, opt, obj, asm_;
};

void jl_init_llvm_codegen_options(int debug_level, unsigned fp_convert_bits,
                                 llvm::ArrayRef<const char *> args, const char *env);
llvm::Expected<std::unique_ptr<llvm::TargetMachine>> createAOTTargetMachine(
    const llvm::Triple &triple, llvm::StringRef cpu, llvm::StringRef features,
    llvm::TargetOptions options, int optlevel);
llvm::Expected<AOTOutputs> emitImageMember(llvm::Module &M, llvm::TargetMachine &TM, int optlevel,
                                          bool bitcode, bool object, bool assembly);

#if defined(_OS_WASI_) || defined(JL_IMAGE_EMITTER)
#include <llvm/ADT/STLFunctionalExtras.h>
// Compiles M to a wasm object with `emit` until every frame record is large
// enough, growing the records; `obj` holds the object compiled last.
llvm::Error size_wasm_frames(llvm::Module &M, llvm::SmallVectorImpl<char> &obj,
                             llvm::function_ref<llvm::Error(llvm::Module &, llvm::SmallVectorImpl<char> &)> emit);
#endif

#endif
