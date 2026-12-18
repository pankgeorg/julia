// This file is a part of Julia. License is MIT: https://julialang.org/license

// Implementation limits that WebAssembly engines share (the JavaScript API's
// "Implementation-defined Limits"; V8, SpiderMonkey and JavaScriptCore use the
// same values). An engine refuses to compile a module that exceeds any of them.

#ifndef JL_WASM_LIMITS_H
#define JL_WASM_LIMITS_H

#include <stdint.h>

// per function
#define JL_WASM_MAX_FUNCTION_PARAMS 1000
#define JL_WASM_MAX_FUNCTION_RESULTS 1000
// parameters included
#define JL_WASM_MAX_FUNCTION_LOCALS 50000
// bytes of a function body, its locals declarations included
#define JL_WASM_MAX_FUNCTION_SIZE 7654321

// per module
#define JL_WASM_MAX_MODULE_SIZE 1073741824
#define JL_WASM_MAX_TYPES 1000000
#define JL_WASM_MAX_FUNCTIONS 1000000
#define JL_WASM_MAX_IMPORTS 1000000
#define JL_WASM_MAX_EXPORTS 1000000
#define JL_WASM_MAX_GLOBALS 1000000
#define JL_WASM_MAX_DATA_SEGMENTS 100000
#define JL_WASM_MAX_TABLE_SIZE 10000000
#define JL_WASM_MAX_MEMORY32_PAGES 65536
#define JL_WASM_MAX_MEMORY64_PAGES 262144

// A specialized signature is used only if it lowers to at most this many
// parameters; the rest of JL_WASM_MAX_FUNCTION_PARAMS is left for parameters a
// code generator or backend may add that the count does not model.
#define JL_WASM_MAX_SPECSIG_PARAMS (JL_WASM_MAX_FUNCTION_PARAMS - 32)

#ifdef __cplusplus
namespace llvm {
template <typename T> class SmallVectorImpl;
class Function;
class FunctionType;
class Type;
namespace wasm { struct WasmFunction; }
}
// The encoded body, including the local declarations and excluding the length field.
uint64_t jl_wasm_function_body_size(const llvm::wasm::WasmFunction &F);
// The alternatives that bring an optimized function whose body is over
// JL_WASM_MAX_FUNCTION_SIZE within it, in the order they are tried.
enum jl_wasm_shrink_t {
    JL_WASM_SHRINK_MINSIZE, // the backend's size-oriented choices for the function
    JL_WASM_SHRINK_OUTLINE, // single-entry regions moved into helper functions
    JL_WASM_SHRINK_SPLIT,   // long blocks cut at instruction boundaries into helper functions
    JL_WASM_SHRINK_COUNT
};
const char *jl_wasm_shrink_name(unsigned how);
// Applies alternative `how` to F, whose body was `size` bytes, aiming for
// bodies of at most `limit` bytes (at most JL_WASM_MAX_FUNCTION_SIZE), adding
// the functions it creates to `helpers`. Returns false if it leaves F unchanged.
// A helper carries jl_wasm_part_md, calls F's linear-stack check first if F
// has one, and is kept within JL_WASM_MAX_FUNCTION_LOCALS; code moves into it
// only if every handler it enters is left in it (wasm-limits.cpp). Frame
// sizing counts a helper's engine frame in the record of the function that
// calls it (wasm-frames.cpp).
bool jl_wasm_shrink_function(llvm::Function &F, unsigned how, uint64_t size, uint64_t limit,
                             llvm::SmallVectorImpl<llvm::Function*> &helpers);
inline constexpr char jl_wasm_part_md[] = "julia.wasm_part";
// The module flag of an image member whose producer left methods without
// code: one line per method, "symbol<TAB>name<TAB>signature".
inline constexpr char jl_wasm_image_omissions_flag[] = "julia.wasm.image.omissions";
// The number of WebAssembly values a value of type T lowers to, for a target
// with or without the simd128 feature.
uint64_t jl_wasm_lowered_values(llvm::Type *T, bool simd128);
// The number of parameters a function of type FT takes once lowered to WebAssembly.
uint64_t jl_wasm_lowered_params(llvm::FunctionType *FT, bool swiftcc, bool has_swiftself, bool simd128);
// Keeps F, optimized for a WebAssembly target, within JL_WASM_MAX_FUNCTION_LOCALS.
void jl_wasm_bound_locals(llvm::Function &F);
#endif

#endif
