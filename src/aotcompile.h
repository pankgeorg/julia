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
// enough, growing the records; `obj` holds the object compiled last. The
// object's engine steps are registered by a constructor it gains, or, when
// `steps` is given, left there for the caller to register before any of the
// object's code runs, and the object has no constructor.
// After each round, `adjust` may change M in view of the object; if it does,
// M is compiled again before the object is final.
namespace llvm { namespace object { class WasmObjectFile; } }
struct WasmEngineSteps { uint64_t step = 0, step_out = 0; unsigned rounds = 0; };
llvm::Error size_wasm_frames(llvm::Module &M, llvm::SmallVectorImpl<char> &obj,
                             llvm::function_ref<llvm::Error(llvm::Module &, llvm::SmallVectorImpl<char> &)> emit,
                             WasmEngineSteps *steps = nullptr,
                             llvm::function_ref<bool(llvm::Module &, const llvm::object::WasmObjectFile &)> adjust = {});

#include <string>
#include "wasm-limits.h"
// A function of an image member whose WebAssembly body was over the limit
// when first compiled, and what was done about it.
struct WasmBodyRecord {
    std::string symbol;
    uint64_t size = 0;                        // the body when first compiled
    uint64_t final_size = 0;                  // the body in the member's object
    uint64_t largest_helper = 0;              // the largest body outlined from it
    uint64_t locals = 0;                      // the most locals of it or a helper, parameters included
    llvm::SmallVector<std::string, 4> tried;  // each alternative applied, in order
    unsigned helpers = 0;
    // Within the limit, with every helper, in the member's object.
    bool fits(uint64_t limit) const
    {
        return final_size <= limit && largest_helper <= limit && locals <= JL_WASM_MAX_FUNCTION_LOCALS;
    }
};
// The member is compiled again at most this many times to change functions
// over the limit, and an alternative is applied to a function again only if
// the last time it made the function's body smaller.
#define JL_WASM_SHRINK_ROUNDS 8
struct WasmBodyLimit {
    unsigned alternatives = ~0u; // bit i enables jl_wasm_shrink_t alternative i
    uint64_t limit = JL_WASM_MAX_FUNCTION_SIZE; // at most JL_WASM_MAX_FUNCTION_SIZE
    unsigned rounds = 0;         // the times the member changed
    llvm::SmallVector<WasmBodyRecord, 0> records;
};
// Emits M as emitImageMember does, bringing each function over the body limit
// within it by the alternatives of jl_wasm_shrink_function, in order, and
// recording each such function in `bodies`.
llvm::Expected<AOTOutputs> emitImageMember(llvm::Module &M, llvm::TargetMachine &TM, int optlevel,
                                          bool bitcode, bool object, bool assembly, WasmBodyLimit &bodies);
#endif

#endif
