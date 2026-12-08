// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "llvm-version.h"

#include <llvm/ADT/StringMap.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Object/Wasm.h>
#include <llvm/Support/MathExtras.h>
#include <llvm/Transforms/Utils/Cloning.h>

#include "aotcompile.h"

using namespace llvm;

// Wasm engines keep a function's locals, operand stack and outgoing arguments
// on a stack of their own that the module cannot see, and exhausting it
// unwinds every frame without running a handler (wasm-host.h). The runtime
// keeps each task's linear stack within the engine stack it was told of, less
// a reserve (julia_internal.h), and so keeps the engine stack within it as
// long as every function that can recur takes at least as much linear stack as
// the engine frames it brings to the cycle. Each function F with a frame
// record (codegen.cpp) is therefore given a linear frame of at least
//   engine(F) + JL_WASM_DISPATCH_ENGINE (if F calls the runtime or calls
//   indirectly) + its entry
// bytes: its own engine frame, the runtime's dispatch it may call
// (jl_apply_generic, jl_invoke, jl_invoke_oc), and the largest engine frame of
// what may call it from the runtime's dispatch: a function of the same object
// without a record that calls it (a jlcall wrapper), or, if the runtime may
// hold its address, jl_fptr_args or jl_fptr_sparam (JL_WASM_ENTRY_ENGINE). The
// two constants bound those runtime functions' engine frames by the same
// estimate. Runtime functions that call back into Julia by any other path
// meter their own frames and the dispatch they make (JL_WASM_ENGINE_FRAME in
// julia_internal.h).
#define JL_WASM_DISPATCH_ENGINE 256
#define JL_WASM_ENTRY_ENGINE 224

namespace {
struct WasmFrameShape {
    uint64_t values = 0;      // parameters and locals
    uint64_t value_bytes = 0; // their sizes
    uint64_t v128 = 0;
    uint64_t max_stack = 0;   // deepest operand stack, in values
    uint64_t max_args = 0;    // most arguments of a call
    uint64_t frame = 0;       // linear frame taken from __stack_pointer
    bool indirect = false;
    SmallVector<uint32_t, 4> callees;
};
}

static unsigned wasm_value_bytes(uint8_t t)
{
    switch (t) {
    case wasm::WASM_TYPE_I32: case wasm::WASM_TYPE_F32: return 4;
    case wasm::WASM_TYPE_V128: return 16;
    default: return 8;
    }
}

// An upper bound of the engine frame of a function of this shape: the larger
// of two fits, each the maximum over the tiers of one engine measured on
// arm64 by recursing with every value live across the call, and an eighth
// more for what they do not capture (an optimizing tier inlining a callee).
// V8 (Liftoff, TurboFan) gives each value a slot of 8 bytes and a vector two;
// SpiderMonkey (baseline, Ion) gives each its size. Arguments past those
// passed in registers are stored in the caller's frame.
static uint64_t wasm_engine_frame(const WasmFrameShape &f)
{
    uint64_t stacked = f.max_args > 4 ? f.max_args - 4 : 0;
    uint64_t v8 = 96 + 8 * (f.values + f.v128) + 8 * f.max_stack + 8 * stacked;
    uint64_t sm = 128 + f.value_bytes + 8 * f.max_stack + 16 * stacked;
    uint64_t fit = std::max(v8, sm);
    return fit + fit / 8;
}

// Decodes one function body far enough to follow the operand stack height of
// its reachable code, its direct calls and its prologue.
static Error wasm_frame_shape(const object::WasmObjectFile &obj, const wasm::WasmFunction &fn,
                              ArrayRef<uint32_t> func_sigs, uint32_t sp_global, WasmFrameShape &f)
{
    auto sigs = obj.types();
    const wasm::WasmSignature &sig = sigs[fn.SigIndex];
    for (auto t : sig.Params) {
        f.values++;
        f.value_bytes += wasm_value_bytes((uint8_t)t);
        f.v128 += t == wasm::ValType::V128;
    }
    for (auto &l : fn.Locals) {
        f.values += l.Count;
        f.value_bytes += (uint64_t)l.Count * wasm_value_bytes(l.Type);
        f.v128 += l.Type == wasm::WASM_TYPE_V128 ? l.Count : 0;
    }
    const uint8_t *p = fn.Body.begin(), *end = fn.Body.end();
    bool bad = false;
    auto u8 = [&]() -> uint8_t { if (p >= end) { bad = true; return 0; } return *p++; };
    auto uleb = [&]() -> uint64_t {
        uint64_t r = 0; unsigned sh = 0; uint8_t b;
        do { b = u8(); if (sh < 64) r |= (uint64_t)(b & 0x7f) << sh; sh += 7; } while ((b & 0x80) && !bad);
        return r;
    };
    auto sleb = [&]() -> int64_t {
        int64_t r = 0; unsigned sh = 0; uint8_t b;
        do { b = u8(); if (sh < 64) r |= (int64_t)(b & 0x7f) << sh; sh += 7; } while ((b & 0x80) && !bad);
        if (sh < 64 && (b & 0x40)) r |= -((int64_t)1 << sh);
        return r;
    };
    struct Ctl { uint64_t h, results; bool dead; };
    SmallVector<Ctl, 16> ctl;
    ctl.push_back({0, sig.Returns.size(), false});
    uint64_t h = 0;
    bool dead = false;
    auto push = [&](uint64_t k) { if (!dead) { h += k; f.max_stack = std::max(f.max_stack, h); } };
    auto pop = [&](uint64_t k) { if (!dead) h = h >= k ? h - k : 0; };
    auto blocktype = [&](uint64_t &np, uint64_t &nr) {
        uint8_t b = p < end ? *p : 0;
        np = nr = 0;
        if (b == 0x40) { p++; return; }
        if (b >= 0x60) { p++; nr = 1; return; }
        int64_t ti = sleb();
        if (ti < 0 || (size_t)ti >= sigs.size()) { bad = true; return; }
        np = sigs[ti].Params.size();
        nr = sigs[ti].Returns.size();
    };
    auto enter = [&](uint64_t np, uint64_t nr) { pop(np); ctl.push_back({h, nr, dead}); push(np); };
    auto call = [&](const wasm::WasmSignature &cs, uint64_t extra, bool tail) {
        f.max_args = std::max<uint64_t>(f.max_args, cs.Params.size());
        pop(cs.Params.size() + extra);
        if (tail) dead = true; else push(cs.Returns.size());
    };
    auto memarg = [&]() { if (uleb() & 0x40) uleb(); uleb(); };
    unsigned n = 0;
    int prologue = 0; // 1: __stack_pointer read, 2: then a constant
    uint64_t k = 0;
    while (p < end && !bad) {
        uint8_t op = u8();
        n++;
        int step = 0;
        switch (op) {
        case 0x00: dead = true; break;                              // unreachable
        case 0x01: break;                                           // nop
        case 0x02: case 0x03: { uint64_t np, nr; blocktype(np, nr); enter(np, nr); break; }
        case 0x04: { pop(1); uint64_t np, nr; blocktype(np, nr); enter(np, nr); break; }
        case 0x05: h = ctl.back().h; dead = ctl.back().dead; break; // else
        case 0x0b: {                                                // end
            Ctl c = ctl.pop_back_val();
            if (ctl.empty()) { p = end; break; }
            h = c.h; dead = c.dead; push(c.results); break;
        }
        case 0x0c: uleb(); dead = true; break;                      // br
        case 0x0d: uleb(); pop(1); break;                           // br_if
        case 0x0e: { uint64_t m = uleb(); for (uint64_t i = 0; i <= m && !bad; i++) uleb(); pop(1); dead = true; break; }
        case 0x0f: dead = true; break;                              // return
        case 0x10: case 0x12: {                                     // call, return_call
            uint64_t ci = uleb();
            if (ci >= func_sigs.size()) { bad = true; break; }
            f.callees.push_back(ci);
            call(sigs[func_sigs[ci]], 0, op == 0x12);
            break;
        }
        case 0x11: case 0x13: {                                     // call_indirect, return_call_indirect
            uint64_t ti = uleb(); uleb();
            if (ti >= sigs.size()) { bad = true; break; }
            f.indirect = true;
            call(sigs[ti], 1, op == 0x13);
            break;
        }
        case 0x08: uleb(); dead = true; break;                      // throw
        case 0x0a: pop(1); dead = true; break;                      // throw_ref
        case 0x1f: {                                                // try_table
            uint64_t np, nr; blocktype(np, nr);
            uint64_t m = uleb();
            for (uint64_t i = 0; i < m && !bad; i++) { uint8_t kind = u8(); if (kind == 0 || kind == 1) uleb(); uleb(); }
            enter(np, nr);
            break;
        }
        case 0x1a: pop(1); break;                                   // drop
        case 0x1b: pop(2); break;                                   // select
        case 0x1c: { uint64_t m = uleb(); for (uint64_t i = 0; i < m; i++) u8(); pop(2); break; }
        case 0x20: uleb(); push(1); break;                          // local.get
        case 0x21: uleb(); pop(1); break;                           // local.set
        case 0x22: uleb(); break;                                   // local.tee
        case 0x23: { uint64_t g = uleb(); push(1); if (g == sp_global && n <= 3 && !prologue) step = 1; break; }
        case 0x24: uleb(); pop(1); break;                           // global.set
        case 0x25: uleb(); break;                                   // table.get
        case 0x26: uleb(); pop(2); break;                           // table.set
        case 0x41: case 0x42: { int64_t v = sleb(); push(1); if (prologue == 1) { k = v; step = 2; } break; }
        case 0x43: p += 4; push(1); break;
        case 0x44: p += 8; push(1); break;
        case 0x6b: case 0x7d:                                       // i32.sub, i64.sub
            if (prologue == 2 && !f.frame) f.frame = k;
            pop(1);
            break;
        case 0x3f: uleb(); push(1); break;                          // memory.size
        case 0x40: uleb(); break;                                   // memory.grow
        case 0xd0: u8(); push(1); break;                            // ref.null
        case 0xd1: break;                                           // ref.is_null
        case 0xd2: uleb(); push(1); break;                          // ref.func
        case 0xfc: {
            uint64_t sub = uleb();
            if (sub <= 7) break;                                    // trunc_sat
            switch (sub) {
            case 8: uleb(); uleb(); pop(3); break;                  // memory.init
            case 9: uleb(); break;                                  // data.drop
            case 10: uleb(); uleb(); pop(3); break;                 // memory.copy
            case 11: uleb(); pop(3); break;                         // memory.fill
            case 12: uleb(); uleb(); pop(3); break;                 // table.init
            case 13: uleb(); break;                                 // elem.drop
            case 14: uleb(); uleb(); pop(3); break;                 // table.copy
            case 15: uleb(); pop(1); break;                         // table.grow
            case 16: uleb(); push(1); break;                        // table.size
            case 17: uleb(); pop(3); break;                         // table.fill
            default: bad = true;
            }
            break;
        }
        default:
            if (op >= 0x28 && op <= 0x35) { memarg(); break; }      // loads
            if (op >= 0x36 && op <= 0x3e) { memarg(); pop(2); break; } // stores
            if (op == 0x45 || op == 0x50 || (op >= 0x67 && op <= 0x69) || (op >= 0x79 && op <= 0x7b) ||
                (op >= 0x8b && op <= 0x91) || (op >= 0x99 && op <= 0x9f) || (op >= 0xa7 && op <= 0xc4))
                break;                                              // unary
            if ((op >= 0x46 && op <= 0x4f) || (op >= 0x51 && op <= 0x66) || (op >= 0x6a && op <= 0x78) ||
                (op >= 0x7c && op <= 0x8a) || (op >= 0x92 && op <= 0x98) || (op >= 0xa0 && op <= 0xa6)) {
                pop(1);                                             // binary
                break;
            }
            bad = true;
        }
        prologue = step;
    }
    if (bad || !ctl.empty())
        return createStringError(inconvertibleErrorCode(), "cannot bound the engine frame of %s: opcode at offset %zu",
                                 fn.SymbolName.str().c_str(), (size_t)(p - fn.Body.begin()));
    return Error::success();
}

// Grows the frame records of M's functions until each linear frame meets the
// bound above, judging from M compiled to an object, which is left in `obj`.
Error size_wasm_frames(Module &M, SmallVectorImpl<char> &obj,
                       function_ref<Error(Module &, SmallVectorImpl<char> &)> emit)
{
    StringMap<AllocaInst*> records;
    for (auto &F : M) {
        if (F.isDeclaration())
            continue;
        for (auto &I : F.getEntryBlock()) {
            auto *AI = dyn_cast<AllocaInst>(&I);
            if (AI && AI->getMetadata("julia.wasm_frame")) {
                records[F.getName()] = AI;
                break;
            }
        }
    }
    const DataLayout &DL = M.getDataLayout();
    for (int round = 0; ; round++) {
        auto clone = CloneModule(M);
        obj.clear();
        if (auto error = emit(*clone, obj))
            return error;
        if (records.empty())
            return Error::success();
        auto bin = object::ObjectFile::createObjectFile(MemoryBufferRef(StringRef(obj.data(), obj.size()), "wasm frames"));
        if (!bin)
            return bin.takeError();
        auto *wobj = dyn_cast<object::WasmObjectFile>(bin->get());
        if (!wobj)
            return createStringError(inconvertibleErrorCode(), "not a wasm object");
        SmallVector<uint32_t, 0> func_sigs;
        SmallVector<bool, 0> calls_runtime;
        uint32_t nglobals = 0, sp_global = UINT32_MAX;
        for (auto &imp : wobj->imports()) {
            if (imp.Kind == wasm::WASM_EXTERNAL_FUNCTION) {
                func_sigs.push_back(imp.SigIndex);
                calls_runtime.push_back(imp.Field != "jl_wasm_stack_check");
            }
            else if (imp.Kind == wasm::WASM_EXTERNAL_GLOBAL && imp.Field == "__stack_pointer")
                sp_global = nglobals++;
            else if (imp.Kind == wasm::WASM_EXTERNAL_GLOBAL)
                nglobals++;
        }
        uint32_t nimported = func_sigs.size();
        for (auto &fn : wobj->functions())
            func_sigs.push_back(fn.SigIndex);
        auto fns = wobj->functions();
        SmallVector<WasmFrameShape, 0> shapes(fns.size());
        SmallVector<uint64_t, 0> entry(fns.size(), 0);
        SmallVector<AllocaInst*, 0> rec(fns.size(), nullptr);
        for (size_t i = 0; i < fns.size(); i++) {
            if (auto error = wasm_frame_shape(*wobj, fns[i], func_sigs, sp_global, shapes[i]))
                return error;
            auto it = records.find(fns[i].SymbolName);
            if (it == records.end())
                continue;
            rec[i] = it->second;
            Function *F = rec[i]->getFunction();
            if (!F->hasLocalLinkage() || F->hasAddressTaken())
                entry[i] = JL_WASM_ENTRY_ENGINE;
        }
        for (size_t i = 0; i < fns.size(); i++) {
            if (rec[i])
                continue;
            uint64_t e = wasm_engine_frame(shapes[i]);
            for (uint32_t c : shapes[i].callees)
                if (c >= nimported && rec[c - nimported])
                    entry[c - nimported] = std::max(entry[c - nimported], e);
        }
        bool grown = false;
        for (size_t i = 0; i < fns.size(); i++) {
            if (!rec[i])
                continue;
            bool dispatch = shapes[i].indirect;
            for (uint32_t c : shapes[i].callees)
                dispatch |= c < nimported && calls_runtime[c];
            uint64_t need = wasm_engine_frame(shapes[i]) + (dispatch ? JL_WASM_DISPATCH_ENGINE : 0) + entry[i];
            if (shapes[i].frame >= need)
                continue;
            if (round >= 3)
                return createStringError(inconvertibleErrorCode(), "the linear frame of %s does not converge to %llu bytes",
                                         fns[i].SymbolName.str().c_str(), (unsigned long long)need);
            AllocaInst *AI = rec[i];
            uint64_t size = DL.getTypeAllocSize(AI->getAllocatedType()).getFixedValue();
            uint64_t grow = alignTo(need - shapes[i].frame, 16);
            AI->setAllocatedType(ArrayType::get(Type::getInt8Ty(M.getContext()), size + grow));
            grown = true;
        }
        if (!grown)
            return Error::success();
    }
}
