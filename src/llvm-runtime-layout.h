// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_LLVM_RUNTIME_LAYOUT_H
#define JL_LLVM_RUNTIME_LAYOUT_H

#include <cstdint>
#include <llvm/Support/Alignment.h>

namespace llvm {
class MDNode;
class Module;
}

struct JuliaRuntimeLayout {
    uint32_t taskGCStack;
    uint32_t taskPTLS;
    uint32_t tlsSafepoint;
    uint32_t tlsGCState;
    uint32_t gcStateAlignment;
    uint32_t gcStateSafe;
    uint32_t gcStateUnsafe;
    uint32_t memoryLength;
    uint32_t memoryPointer;
    uint32_t memorySize;
    uint32_t memoryInlineOffset;
    uint32_t maxPoolPayload;
    uint32_t heapAlignment;
    uint32_t tagSize;
    uint32_t oldMarked;
    uint32_t permNotRemset;
    uint32_t permOrMarked;
    uint32_t maxAlign;
    uint32_t primitive8Align;
    uint32_t primitive16Align;
    uint32_t probeFieldOffset;
    uint32_t probeSize;
    const llvm::MDNode *pools = nullptr;

    bool isWasm() const { return pools != nullptr; }
    int classifyPool(uint64_t payload, int &objectSize) const;
};

struct JuliaGCLayout {
    uint32_t taskGCStack;
    uint32_t taskPTLS;
    uint32_t tlsSafepoint;
    uint32_t tlsGCState;
    uint32_t gcStateSafe;
    uint32_t gcStateUnsafe;
    llvm::Align pointerAlign;
    llvm::Align stateAlign;
    bool isWASI;
};

JuliaRuntimeLayout getJuliaRuntimeLayout(const llvm::Module &M);
uint64_t getJuliaRuntimeLayoutFingerprint(const llvm::Module &M);
void addJuliaRuntimeLayout(llvm::Module &M);

#endif
