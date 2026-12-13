#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_WASM_JIT_TEMPLATE_H
#define JL_WASM_JIT_TEMPLATE_H

#include "wasm-jit-link.h"

namespace jl_wasm_jit {

struct Template {
    enum Target { ElementBase = 1, ChunkSlot, ImportSlot, DataAddress, RootCell };
    enum Encoding { Fixed = 1, SLEB, ULEB, PCRel };
    struct Fixup {
        unsigned area;
        Encoding encoding;
        uint32_t offset;
        Target target;
        uint32_t index;
        int64_t addend;
    };
    struct Import {
        unsigned kind;
        uint32_t type;
        std::string name;
        std::string signature;
    };
    struct Export {
        uint32_t slot;
        std::string signature;
    };

    struct Root {
        unsigned kind;
        uint32_t index;
        std::string symbol;
    };
    llvm::SmallVector<Root, 4> roots;
    llvm::SmallVector<uint8_t, 0> module, data;
    llvm::SmallVector<Fixup, 8> fixups;
    llvm::SmallVector<Import, 8> imports;
    llvm::SmallVector<Export, 2> entries;
    uint32_t slots = 0;
    uint32_t alignment = 1;
};

Status make_template(llvm::ArrayRef<char> bytes, llvm::ArrayRef<llvm::StringRef> entries,
                     Template &result);

}
#endif
#endif
