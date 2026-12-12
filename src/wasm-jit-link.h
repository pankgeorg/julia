#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_WASM_JIT_LINK_H
#define JL_WASM_JIT_LINK_H

#include "wasm-code-install.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/BinaryFormat/Wasm.h"
#include <cstdlib>
#include <memory>
#include <optional>

namespace jl_wasm_jit {

inline constexpr unsigned InstallVersion = JL_WASM_INSTALL_VERSION;
inline constexpr unsigned SymbolMapVersion = 1;
inline constexpr size_t ChunkBudget = JL_WASM_CHUNK_LIMIT;
inline constexpr uint32_t SlotBudget = JL_WASM_SLOT_LIMIT;

enum class Status : int32_t {
    Ok, Unavailable, BadObject, WrongWidth, ChunkLimit, Relocation,
    Unresolved, Signature, TableFull, Compile, Instantiate, Protocol,
    OutOfMemory, NoIR, Unsupported, World, Busy, Stack
};

static_assert(int(Status::OutOfMemory) == JL_WASM_INSTALL_OOM);

struct Symbol {
    uintptr_t address;
    std::optional<llvm::wasm::WasmSignature> signature;
    // A function whose type is not known here; the engine checks it against the import.
    bool engine_typed = false;
};
struct Symbols {
    unsigned version = SymbolMapVersion;
    llvm::StringMap<Symbol> entries;
};

struct LinkStats {
    size_t object_bytes = 0;
    size_t module_bytes = 0;
    uint64_t prepare_ns = 0;
    uint64_t host_compile_ns = 0;
    uint64_t host_instantiate_ns = 0;
    uint32_t retired_slots = 0;
    char symbol[160] = {};
    uint32_t relocations[llvm::wasm::R_WASM_MEMORY_ADDR_LOCREL_I64 + 1] = {};
};

struct LinkedCode {
    using Data = std::unique_ptr<void, decltype(&free)>;
    Data data{nullptr, &free};
    llvm::StringMap<Symbol> entries;
};

Status host_available();
// After the host installs the module, `publishable` decides whether the code is kept; when it
// returns false the installed slots are cleared and retired and the result is Status::World.
Status link(llvm::ArrayRef<char> object, const Symbols &symbols, llvm::ArrayRef<llvm::StringRef> exports,
            LinkedCode &code, LinkStats &stats, llvm::function_ref<bool()> publishable = nullptr);
const char *status_message(Status);

}
#endif

#endif
