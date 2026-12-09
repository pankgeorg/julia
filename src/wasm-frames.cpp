// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "llvm-version.h"
#include "wasm-limits.h"

#include <llvm/ADT/StringMap.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Object/Wasm.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/MathExtras.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

#include <functional>

#include "aotcompile.h"

using namespace llvm;

// Wasm engines keep a function's locals, operand stack and outgoing arguments
// on a stack of their own that the module cannot see, and exhausting it
// unwinds every frame without running a handler (wasm-host.h). The runtime
// keeps each task's linear stack within the engine stack it was told of, less
// a reserve (task.c), and so keeps the engine stack within it as long as
// every function that can recur takes at least as much linear stack as the
// engine frames it brings to the cycle. Each function F with a frame record
// (codegen.cpp) is therefore given a linear frame of at least
//   engine(F) + JL_WASM_DISPATCH_ENGINE (if F calls the runtime or calls
//   indirectly) + entry(F)
// bytes: its own engine frame, the runtime's dispatch it may call
// (jl_apply_generic, jl_invoke, jl_invoke_oc), and the most engine stack the
// frames that lead to F without checking take: a chain of functions of the
// same object without a record that call it (jlcall wrappers, adapters), or,
// if the runtime may hold its address, jl_fptr_args or jl_fptr_sparam
// (JL_WASM_ENTRY_ENGINE). A helper the code of a function was moved into
// (jl_wasm_part_md) has no record, so the engine frames of the helpers F calls,
// down any chain of them, with the dispatch they may call, are counted in F's
// record in place of F's own dispatch when they take more: a cycle through a
// helper passes through F. The two constants bound those runtime functions'
// engine frames by the same estimate. Runtime functions that call back into
// Julia by any other path meter their own frames and the dispatch they make
// (JL_WASM_ENGINE_FRAME in julia_internal.h).
// A function's check runs after the engine has allocated its frame, so the
// engine stack can exceed what the linear stack accounts for by the frames
// entered since the last check that passed: engine(F) + entry(F) for any F,
// recorded or not, plus, where a function without a record calls the runtime's
// dispatch, its own step and the dispatch before the step of the callee. The
// largest of each is registered with the runtime when the module is
// instantiated (jl_wasm_register_engine_step), and the runtime adds them to
// the reserve it keeps below the engine stack.
#define JL_WASM_DISPATCH_ENGINE 256
#define JL_WASM_ENTRY_ENGINE 224

// An opcode the decoder treats as unknown, to exercise the conservative bound.
static cl::opt<int> WasmFramesUnknownOpcode("wasm-frames-unknown-opcode", cl::init(-1), cl::Hidden,
    cl::desc("Bound the engine frame of a function using this one-byte opcode as if it could not be decoded"));

namespace {
struct WasmFrameShape {
    uint64_t values = 0;      // parameters and locals
    uint64_t value_bytes = 0; // their sizes
    uint64_t v128 = 0;
    uint64_t max_stack = 0;   // deepest operand stack, in values
    uint64_t max_args = 0;    // most arguments of a call
    uint64_t max_loads = 0;   // longest run of loads with no store, call or branch between them
    uint64_t frame = 0;       // linear frame taken from __stack_pointer
    bool indirect = false;
    bool simd = false;        // vectors may be on the operand stack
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
// passed in registers are stored in the caller's frame. Operand stack slots
// are counted as vectors in a function that uses vectors. An optimizing tier
// may schedule every load of a run with no store, call or branch between them
// before their uses, so that all their values are live at once: each is
// counted as one more operand stack slot.
static uint64_t wasm_engine_frame(const WasmFrameShape &f)
{
    uint64_t stacked = f.max_args > 4 ? f.max_args - 4 : 0;
    uint64_t slot = f.simd ? 16 : 8;
    uint64_t operands = f.max_stack + f.max_loads;
    uint64_t v8 = 96 + 8 * (f.values + f.v128) + slot * operands + 8 * stacked;
    uint64_t sm = 128 + f.value_bytes + slot * operands + 16 * stacked;
    uint64_t fit = std::max(v8, sm);
    return fit + fit / 8;
}

// Stack effect of a SIMD instruction (prefix 0xfd) and the size of its
// immediates past the memory argument: pops, pushes, a memory argument, lane
// or constant bytes. False for a code it does not know.
static bool wasm_simd_effect(uint32_t sub, unsigned &pops, unsigned &pushes, bool &mem, unsigned &bytes)
{
    pops = 1; pushes = 1; mem = false; bytes = 0;
    auto in = [&](uint32_t lo, uint32_t hi) { return sub >= lo && sub <= hi; };
    if (in(0x00, 0x0a) || in(0x5c, 0x5d)) { mem = true; return true; }           // loads
    if (sub == 0x0b) { mem = true; pops = 2; pushes = 0; return true; }           // v128.store
    if (sub == 0x0c) { pops = 0; bytes = 16; return true; }                       // v128.const
    if (sub == 0x0d) { pops = 2; bytes = 16; return true; }                       // i8x16.shuffle
    if (in(0x15, 0x22)) {                                                         // extract, replace lane
        bytes = 1;
        pops = (sub == 0x17 || sub == 0x1a || sub == 0x1c || sub == 0x1e || sub == 0x20 || sub == 0x22) ? 2 : 1;
        return true;
    }
    if (in(0x54, 0x57)) { mem = true; bytes = 1; pops = 2; return true; }         // load_lane
    if (in(0x58, 0x5b)) { mem = true; bytes = 1; pops = 2; pushes = 0; return true; } // store_lane
    if (sub == 0x52) { pops = 3; return true; }                                   // v128.bitselect
    if (in(0x105, 0x10c) || sub == 0x113) { pops = 3; return true; }             // relaxed madd, laneselect, dot_add
    if (in(0x0f, 0x14) || sub == 0x4d || sub == 0x53 || in(0x5e, 0x64) || in(0x67, 0x6a) ||
        in(0x74, 0x75) || sub == 0x7a || in(0x7c, 0x81) || in(0x83, 0x84) || in(0x87, 0x8a) ||
        sub == 0x94 || in(0xa0, 0xa1) || in(0xa3, 0xa4) || in(0xa7, 0xaa) || in(0xc0, 0xc1) ||
        in(0xc3, 0xc4) || in(0xc7, 0xca) || in(0xe0, 0xe1) || sub == 0xe3 || in(0xec, 0xed) ||
        sub == 0xef || in(0xf8, 0xff) || in(0x101, 0x104))
        return true;                                                              // unary
    if (in(0x0e, 0x0e) || in(0x23, 0x4c) || in(0x4e, 0x51) || in(0x65, 0x66) || in(0x6b, 0x73) ||
        in(0x76, 0x79) || sub == 0x7b || sub == 0x82 || in(0x85, 0x86) || in(0x8b, 0x93) ||
        in(0x95, 0x99) || in(0x9b, 0x9f) || in(0xab, 0xae) || sub == 0xb1 || in(0xb5, 0xba) ||
        in(0xbc, 0xbf) || in(0xcb, 0xce) || sub == 0xd1 || in(0xd5, 0xdf) || in(0xe4, 0xeb) ||
        in(0xf0, 0xf7) || sub == 0x100 || in(0x10d, 0x112)) {
        pops = 2;                                                                 // binary
        return true;
    }
    return false;
}

// Decodes one function body far enough to follow the operand stack height of
// its reachable code, its direct calls and its prologue. Returns the offset in
// the body of the first instruction it cannot decode, or the body's size; `f`
// then describes the code before that offset.
static size_t wasm_frame_shape(const object::WasmObjectFile &obj, const wasm::WasmFunction &fn,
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
    f.simd = f.v128 != 0;
    for (auto t : sig.Returns)
        f.simd |= t == wasm::ValType::V128;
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
    auto skip = [&](size_t k) { if ((size_t)(end - p) < k) bad = true; else p += k; };
    // h: the height below the block's parameters; params are pushed again at `else`
    struct Ctl { uint64_t h, params, results; bool dead; };
    SmallVector<Ctl, 16> ctl;
    ctl.push_back({0, 0, sig.Returns.size(), false});
    uint64_t h = 0;
    bool dead = false;
    auto push = [&](uint64_t k) { if (!dead) { h += k; f.max_stack = std::max(f.max_stack, h); } };
    auto pop = [&](uint64_t k) { if (!dead) h = h >= k ? h - k : 0; };
    // A block type is 0x40 (none), a value type (one result; the reference
    // types 0x63 and 0x64 are followed by a heap type) or an s33 type index.
    auto blocktype = [&](uint64_t &np, uint64_t &nr) {
        np = nr = 0;
        int64_t v = sleb();
        if (bad)
            return;
        if (v >= 0) {
            if ((uint64_t)v >= sigs.size()) { bad = true; return; }
            np = sigs[v].Params.size();
            nr = sigs[v].Returns.size();
            for (auto t : sigs[v].Params)
                f.simd |= t == wasm::ValType::V128;
            for (auto t : sigs[v].Returns)
                f.simd |= t == wasm::ValType::V128;
            return;
        }
        if (v == -0x40)
            return;
        if (v == -0x1d || v == -0x1c)
            sleb();
        if (v == -0x05)
            f.simd = true;
        nr = 1;
    };
    auto enter = [&](uint64_t np, uint64_t nr) { pop(np); ctl.push_back({h, np, nr, dead}); push(np); };
    auto call = [&](const wasm::WasmSignature &cs, uint64_t extra, bool tail) {
        f.max_args = std::max<uint64_t>(f.max_args, cs.Params.size());
        for (auto t : cs.Returns)
            f.simd |= t == wasm::ValType::V128;
        pop(cs.Params.size() + extra);
        if (tail) dead = true; else push(cs.Returns.size());
    };
    auto memarg = [&]() { if (uleb() & 0x40) uleb(); uleb(); };
    uint64_t loads = 0;
    auto load = [&]() { loads++; f.max_loads = std::max(f.max_loads, loads); };
    unsigned n = 0;
    int prologue = 0; // 1: __stack_pointer read, 2: then a constant
    uint64_t k = 0;
    const uint8_t *at = p;
    while (p < end && !bad) {
        at = p;
        uint8_t op = u8();
        n++;
        int step = 0;
        if ((int)op == WasmFramesUnknownOpcode) {
            bad = true;
            break;
        }
        if ((op >= 0x02 && op <= 0x13) || (op >= 0x36 && op <= 0x3e) || op == 0x1f || op == 0x40)
            loads = 0;                                              // control, calls, stores, memory.grow
        switch (op) {
        case 0x00: dead = true; break;                              // unreachable
        case 0x01: break;                                           // nop
        case 0x02: case 0x03: { uint64_t np, nr; blocktype(np, nr); enter(np, nr); break; }
        case 0x04: { pop(1); uint64_t np, nr; blocktype(np, nr); enter(np, nr); break; }
        case 0x05:                                                  // else
            if (ctl.size() < 2) { bad = true; break; }
            h = ctl.back().h; dead = ctl.back().dead; push(ctl.back().params);
            break;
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
        case 0x1c: {                                                // select t*
            uint64_t m = uleb();
            for (uint64_t i = 0; i < m && !bad; i++) f.simd |= u8() == wasm::WASM_TYPE_V128;
            pop(2);
            break;
        }
        case 0x20: uleb(); push(1); break;                          // local.get
        case 0x21: uleb(); pop(1); break;                           // local.set
        case 0x22: uleb(); break;                                   // local.tee
        case 0x23: { uint64_t g = uleb(); push(1); if (g == sp_global && n <= 3 && !prologue) step = 1; break; }
        case 0x24: uleb(); pop(1); break;                           // global.set
        case 0x25: uleb(); break;                                   // table.get
        case 0x26: uleb(); pop(2); break;                           // table.set
        case 0x41: case 0x42: { int64_t v = sleb(); push(1); if (prologue == 1) { k = v; step = 2; } break; }
        case 0x43: skip(4); push(1); break;
        case 0x44: skip(8); push(1); break;
        case 0x6b: case 0x7d:                                       // i32.sub, i64.sub
            if (prologue == 2 && !f.frame) f.frame = k;
            pop(1);
            break;
        case 0x3f: uleb(); push(1); break;                          // memory.size
        case 0x40: uleb(); break;                                   // memory.grow
        case 0xd0: sleb(); push(1); break;                          // ref.null
        case 0xd1: break;                                           // ref.is_null
        case 0xd2: uleb(); push(1); break;                          // ref.func
        case 0xfc: {
            uint64_t sub = uleb();
            if (sub <= 7) break;                                    // trunc_sat
            if (sub == 8 || sub == 10 || sub == 11)
                loads = 0;                                          // memory.init, copy, fill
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
        case 0xfd: {
            unsigned pops, pushes, bytes;
            bool mem;
            uint64_t sub = uleb();
            if (sub > UINT32_MAX || !wasm_simd_effect((uint32_t)sub, pops, pushes, mem, bytes)) {
                bad = true;
                break;
            }
            f.simd = true;
            if (mem && pushes == 0)
                loads = 0;                                          // stores
            else if (mem)
                load();
            if (mem)
                memarg();
            skip(bytes);
            pop(pops);
            push(pushes);
            break;
        }
        default:
            if (op >= 0x28 && op <= 0x35) { memarg(); load(); break; } // loads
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
        return at - fn.Body.begin();
    return fn.Body.size();
}

// Completes the shape of a function whose body could be decoded only up to
// `at`: what follows may make any call the relocations there name, an indirect
// call, a call with any signature's arguments, and may grow the operand stack
// by at most the most values one instruction pushes (a call's results) per
// byte left. Vectors are assumed.
static void wasm_frame_shape_rest(const object::WasmObjectFile &obj, const wasm::WasmFunction &fn,
                                  ArrayRef<wasm::WasmRelocation> code_relocs,
                                  ArrayRef<int64_t> symbol_function, size_t at, WasmFrameShape &f)
{
    uint64_t most = 1;
    for (auto &s : obj.types()) {
        most = std::max<uint64_t>(most, s.Returns.size());
        f.max_args = std::max<uint64_t>(f.max_args, s.Params.size());
    }
    f.max_stack += most * (fn.Body.size() - at);
    f.simd = true;
    f.indirect = true;
    uint64_t body = fn.CodeSectionOffset + fn.Size - fn.Body.size();
    for (auto &r : code_relocs) {
        if (r.Offset < body + at || r.Offset >= body + fn.Body.size())
            continue;
        if (r.Type == wasm::R_WASM_FUNCTION_INDEX_LEB && r.Index < symbol_function.size() &&
            symbol_function[r.Index] >= 0)
            f.callees.push_back((uint32_t)symbol_function[r.Index]);
    }
}

// Grows the frame records of M's functions until each linear frame meets the
// bound above, judging from M compiled to an object, which is left in `obj`.
Error size_wasm_frames(Module &M, SmallVectorImpl<char> &obj,
                       function_ref<Error(Module &, SmallVectorImpl<char> &)> emit,
                       WasmEngineSteps *steps,
                       function_ref<bool(Module &, const object::WasmObjectFile &)> adjust)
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
    Function *step_ctor = nullptr;
    CallInst *step_call = nullptr;
    for (int round = 0; ; round++) {
        if (steps)
            steps->rounds = round + 1;
        auto clone = CloneModule(M);
        obj.clear();
        if (auto error = emit(*clone, obj))
            return error;
        auto bin = object::ObjectFile::createObjectFile(MemoryBufferRef(StringRef(obj.data(), obj.size()), "wasm frames"));
        if (!bin)
            return bin.takeError();
        auto *wobj = dyn_cast<object::WasmObjectFile>(bin->get());
        if (!wobj)
            return createStringError(inconvertibleErrorCode(), "not a wasm object");
        // Records are sized from the object of a module that `adjust` leaves as it is.
        if (adjust && adjust(M, *wobj))
            continue;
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
        ArrayRef<wasm::WasmRelocation> code_relocs;
        for (auto &sec : wobj->sections()) {
            auto &ws = wobj->getWasmSection(sec);
            if (ws.Type == wasm::WASM_SEC_CODE)
                code_relocs = ws.Relocations;
        }
        SmallVector<int64_t, 0> symbol_function;
        for (auto &sym : wobj->symbols()) {
            auto &ws = wobj->getWasmSymbol(sym);
            symbol_function.push_back(ws.isTypeFunction() ? (int64_t)ws.Info.ElementIndex : -1);
        }
        SmallVector<WasmFrameShape, 0> shapes(fns.size());
        SmallVector<uint64_t, 0> engine(fns.size(), 0);
        SmallVector<AllocaInst*, 0> rec(fns.size(), nullptr);
        SmallVector<bool, 0> skip(fns.size(), false);
        SmallVector<bool, 0> part(fns.size(), false);
        for (size_t i = 0; i < fns.size(); i++) {
            if (step_ctor && fns[i].SymbolName == step_ctor->getName()) {
                skip[i] = true;
                continue;
            }
            size_t at = wasm_frame_shape(*wobj, fns[i], func_sigs, sp_global, shapes[i]);
            if (at < fns[i].Body.size()) {
                wasm_frame_shape_rest(*wobj, fns[i], code_relocs, symbol_function, at, shapes[i]);
                if (round == 0)
                    errs() << "warning: the engine frame of " << fns[i].SymbolName
                           << " is bounded conservatively: its code is not decoded from offset " << at << "\n";
            }
            engine[i] = wasm_engine_frame(shapes[i]);
            auto it = records.find(fns[i].SymbolName);
            if (it != records.end())
                rec[i] = it->second;
            Function *G = M.getFunction(fns[i].SymbolName);
            part[i] = G && G->getMetadata(jl_wasm_part_md);
        }
        // The callers without a record of each function in this object.
        SmallVector<SmallVector<uint32_t, 2>, 0> plain_callers(fns.size());
        for (size_t i = 0; i < fns.size(); i++) {
            if (rec[i] || skip[i])
                continue;
            for (uint32_t c : shapes[i].callees)
                if (c >= nimported)
                    plain_callers[c - nimported].push_back(i);
        }
        // entry(F): the most engine stack the frames without a check that
        // lead to F from the last frame that checked take, F's own excluded:
        // a chain of callers without a record in this object (wrappers and
        // adapters), or jl_fptr_args or jl_fptr_sparam if the runtime may
        // hold F's address and F has a record.
        SmallVector<uint64_t, 0> entry(fns.size(), 0);
        SmallVector<uint8_t, 0> state(fns.size(), 0);
        std::function<uint64_t(size_t)> entry_of = [&](size_t i) -> uint64_t {
            if (state[i] == 2)
                return entry[i];
            if (state[i] == 1) {
                if (round == 0)
                    errs() << "warning: functions without a frame record call each other through "
                           << fns[i].SymbolName << ": their recursion is not metered\n";
                return 0;
            }
            state[i] = 1;
            uint64_t e = 0;
            if (rec[i]) {
                Function *F = rec[i]->getFunction();
                if (!F->hasLocalLinkage() || F->hasAddressTaken())
                    e = JL_WASM_ENTRY_ENGINE;
            }
            for (uint32_t g : plain_callers[i])
                e = std::max(e, engine[g] + entry_of(g));
            state[i] = 2;
            return entry[i] = e;
        };
        // The largest step between two checks that ends in this object, and
        // the largest that leaves it through the runtime's dispatch from a
        // function without a record, to end in a frame of any object.
        uint64_t step = 0, step_out = 0;
        for (size_t i = 0; i < fns.size(); i++) {
            if (skip[i])
                continue;
            uint64_t s = engine[i] + entry_of(i);
            step = std::max(step, s);
            if (rec[i])
                continue;
            bool dispatch = shapes[i].indirect;
            for (uint32_t c : shapes[i].callees)
                dispatch |= c < nimported && calls_runtime[c];
            if (dispatch)
                step_out = std::max(step_out, s + JL_WASM_DISPATCH_ENGINE);
        }
        auto dispatches = [&](size_t i) {
            bool dispatch = shapes[i].indirect;
            for (uint32_t c : shapes[i].callees)
                dispatch |= c < nimported && calls_runtime[c];
            return dispatch;
        };
        // down(F): the most engine stack the helpers F calls take, down any
        // chain of them, with the dispatch each may call.
        SmallVector<uint64_t, 0> down(fns.size(), 0);
        SmallVector<uint8_t, 0> down_state(fns.size(), 0);
        std::function<uint64_t(size_t)> down_of = [&](size_t i) -> uint64_t {
            if (down_state[i])
                return down[i];
            down_state[i] = 1;
            uint64_t d = 0;
            for (uint32_t c : shapes[i].callees) {
                if (c < nimported || !part[c - nimported])
                    continue;
                size_t j = c - nimported;
                d = std::max(d, engine[j] + (dispatches(j) ? JL_WASM_DISPATCH_ENGINE : 0) + down_of(j));
            }
            return down[i] = d;
        };
        bool grown = false;
        for (size_t i = 0; i < fns.size(); i++) {
            if (!rec[i])
                continue;
            uint64_t below = std::max<uint64_t>(dispatches(i) ? JL_WASM_DISPATCH_ENGINE : 0, down_of(i));
            uint64_t need = engine[i] + below + entry[i];
            AllocaInst *AI = rec[i];
            uint64_t size = DL.getTypeAllocSize(AI->getAllocatedType()).getFixedValue();
            // The record lies in the linear frame: the frame is at least its
            // size where the prologue is not recognized, so growing converges.
            uint64_t frame = std::max(shapes[i].frame, size);
            if (frame >= need)
                continue;
            uint64_t grow = alignTo(need - frame, 16);
            AI->setAllocatedType(ArrayType::get(Type::getInt8Ty(M.getContext()), size + grow));
            grown = true;
        }
        // The steps do not depend on the records' sizes; they are registered
        // when the module is instantiated, before any of it runs.
        if (steps) {
            steps->step = step;
            steps->step_out = step_out;
            if (!grown)
                return Error::success();
            continue;
        }
        if (step == 0 && step_out == 0 && !step_ctor)
            return Error::success();
        Type *T_size = DL.getIntPtrType(M.getContext());
        if (!step_ctor) {
            FunctionCallee reg = M.getOrInsertFunction("jl_wasm_register_engine_step",
                FunctionType::get(Type::getVoidTy(M.getContext()), {T_size, T_size}, false));
            step_ctor = Function::Create(FunctionType::get(Type::getVoidTy(M.getContext()), false),
                                         GlobalValue::InternalLinkage, "jl_wasm_engine_step", M);
            IRBuilder<> b(BasicBlock::Create(M.getContext(), "top", step_ctor));
            step_call = b.CreateCall(reg, {ConstantInt::get(T_size, 0), ConstantInt::get(T_size, 0)});
            b.CreateRetVoid();
            appendToGlobalCtors(M, step_ctor, 65535);
        }
        for (unsigned a = 0; a < 2; a++) {
            Constant *v = ConstantInt::get(T_size, a == 0 ? step : step_out);
            if (step_call->getArgOperand(a) != v) {
                step_call->setArgOperand(a, v);
                grown = true;
            }
        }
        if (!grown)
            return Error::success();
    }
}
