#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"
#include "julia_internal.h"
#include "builtin_proto.h"
#include "wasm-host.h"
#include "wasm-jit-tier.h"
#include "wasm-pkgimage-emit.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Host.h"

extern "C" uint8_t jl_cache_flags(void);
extern "C" uint64_t jl_runtime_layout_fingerprint(void) JL_NOTSAFEPOINT;

using namespace llvm;

namespace jl_wasm_jit {

static jl_value_t *literal(jl_value_t *v, size_t world)
{
    if (jl_is_binding_partition(v)) {
        auto *part = (jl_binding_partition_t*)v;
        if (!jl_bkind_is_real_constant(jl_binding_kind(part)) ||
            world < jl_atomic_load_relaxed(&part->min_world) || world > jl_atomic_load_acquire(&part->max_world))
            return nullptr;
        return part->restriction;
    }
    return jl_is_quotenode(v) ? jl_fieldref_noalloc(v, 0) : v;
}

static bool scalar(jl_value_t *v, size_t world)
{
    if (!v || jl_is_ssavalue(v))
        return true;
    if (jl_is_slotnumber(v) || jl_is_argument(v))
        return jl_slot_number(v) == 2;
    v = literal(v, world);
    return v && (jl_is_long(v) || jl_is_bool(v));
}

// Only integer and boolean operations can reach lowering. In particular no
// foreigncall, llvmcall, pointer conversion, callback or out-of-line callee.
const char *check_source(jl_code_info_t *src, size_t world)
{
    for (size_t i = 0; i < jl_array_nrows(src->code); i++) {
        jl_value_t *v = jl_array_ptr_ref(src->code, i);
        if (jl_is_gotonode(v))
            continue;
        if (jl_is_phinode(v)) {
            auto *values = (jl_array_t*)jl_fieldref_noalloc(v, 1);
            for (size_t j = 0; j < jl_array_nrows(values); j++)
                if (!scalar(jl_array_ptr_ref(values, j), world))
                    return "ROOT";
        }
        else if (jl_is_expr(v)) {
            auto *e = (jl_expr_t*)v;
            if (e->head == jl_invoke_sym)
                return "EDGE";
            if (e->head != jl_call_sym || !jl_expr_nargs(e))
                return "UNSUPPORTED";
            auto *fn = literal(jl_exprarg(e, 0), world);
            if (fn != BUILTIN(is)) {
                if (!fn || !jl_is_intrinsic(fn))
                    return "UNSUPPORTED";
                StringRef name = jl_intrinsic_name(*(uint32_t*)jl_data_ptr(fn));
                if (name != "add_int" && name != "sub_int" && name != "mul_int" &&
                    name != "sle_int" && name != "slt_int" && name != "not_int" && name != "eq_int")
                    return name.contains("pointer") || name == "bitcast" ? "ROOT" : "UNSUPPORTED";
            }
            for (size_t j = 1; j < jl_expr_nargs(e); j++)
                if (!scalar(jl_exprarg(e, j), world))
                    return "ROOT";
        }
        else {
            if (jl_is_gotoifnot(v) || jl_is_returnnode(v))
                v = jl_fieldref_noalloc(v, 0);
            if (!scalar(v, world))
                return "ROOT";
        }
    }
    return nullptr;
}

namespace {
struct Request {
    uint8_t digest[32];
    uint32_t length;
    uint32_t reserved;
    char *result;
    uint32_t ordinal;
    uint32_t flags;
};
static_assert(offsetof(Request, result) == 40);
Request request;

const char *identity(jl_wasm_pkg_status_t status)
{
    switch (status) {
    case JL_WASM_PKG_OK: return nullptr;
    case JL_WASM_PKG_OWNER: return "OWNER";
    case JL_WASM_PKG_ABI: return "ABI";
    case JL_WASM_PKG_ROOT: return "ROOT";
    default: return "IDENTITY";
    }
}

bool available(jl_code_instance_t *ci)
{
    return !jl_atomic_load_acquire(&ci->specptr.fptr) && !jl_atomic_load_acquire(&ci->invoke);
}

const char *produce(Capture &capture)
{
    auto &key = capture.key;
    jl_code_instance_t *ci;
    if (auto reason = identity(jl_wasm_pkg_lookup(capture.pkg, &key, &ci)))
        return reason;
    if (!available(ci))
        return "OWNER";
    size_t world = jl_get_world_counter();
    switch (emit_package(capture, ci, world)) {
    case Status::Ok: break;
    case Status::Signature: return "ABI";
    case Status::Unresolved: return "ROOT";
    case Status::NoIR: return "NO_IR";
    case Status::World: return "IDENTITY";
    case Status::TableFull:
    case Status::ChunkLimit:
    case Status::Stack:
    case Status::OutOfMemory: return "LIMIT";
    default: return capture.reason;
    }
    auto &r = capture.recipe;
    if (r.entries.size() != 2 || !jl_wasm_pkg_entry_abi(&key, r.entries[0].signature.c_str(),
                                                       r.entries[1].signature.c_str()))
        return "ABI";
    if (capture.step > ChunkBudget || capture.step_out > ChunkBudget)
        return "LIMIT";
    for (auto &item : r.imports)
        if (!item.kind && !jl_wasm_pkg_helper(item.name.c_str(), item.signature.c_str()))
            return "UNSUPPORTED";
    if (llvm::none_of(r.fixups, [](const auto &f) { return f.target == Template::RootCell; }))
        return "ROOT";
    if (auto reason = identity(jl_wasm_pkg_frame(capture.pkg, &key, (jl_value_t*)ci)))
        return reason;
    if (world != jl_get_world_counter())
        return "IDENTITY";
    return available(ci) ? nullptr : "OWNER";
}

void write_recipe(raw_ostream &os, const Capture &capture)
{
    const auto &key = capture.key;
    const auto &r = capture.recipe;
    os << R"(,"witness":")" << toHex(key.witness, true)
       << R"(","returnAbi":)" << unsigned(key.return_abi) << R"(,"invokeApi":)" << unsigned(key.invoke)
       << R"(,"spec":)" << r.entries[0].slot << R"(,"invoke":)" << r.entries[1].slot
       << R"(,"step":)" << capture.step << R"(,"stepOut":)" << capture.step_out
       << R"(,"slots":)" << r.slots << R"(,"template":")" << toHex(r.module, true)
       << R"(","align":)" << r.alignment << R"(,"data":")" << toHex(r.data, true) << R"(","imports":[)";
    for (auto [i, item] : enumerate(r.imports)) {
        if (i)
            os << ',';
        os << R"({"kind":)" << item.kind;
        if (item.type != UINT32_MAX)
            os << R"(,"type":)" << item.type;
        if (!item.kind)
            os << R"(,"name":")" << item.name << R"(","signature":")" << item.signature << '"';
        os << '}';
    }
    os << R"(],"fixups":[)";
    for (auto [i, f] : enumerate(r.fixups)) {
        if (i)
            os << ',';
        os << R"({"area":)" << f.area << R"(,"encoding":)" << unsigned(f.encoding)
           << R"(,"offset":)" << f.offset << R"(,"target":)" << unsigned(f.target)
           << R"(,"index":)" << f.index << R"(,"addend":")" << f.addend << R"("})";
    }
    os << ']';
}

void capture_package(jl_wasm_pkg_t *pkg)
{
    if (memcmp(request.digest, jl_wasm_pkg_digest(pkg), 32))
        return;
    jl_wasm_pkg_hook = nullptr;
    auto *mod = jl_wasm_pkg_module(pkg);
    std::string bytes;
    raw_string_ostream os(bytes);
    os << R"({"uuid":")" << format_hex_no_prefix(mod->uuid.hi, 16) << format_hex_no_prefix(mod->uuid.lo, 16)
       << R"(","buildId":")" << format_hex_no_prefix(mod->build_id.hi, 16) << format_hex_no_prefix(mod->build_id.lo, 16)
       << R"(","layout":")" << format_hex_no_prefix(jl_runtime_layout_fingerprint(), 16)
       << R"(","triple":")" << sys::getProcessTriple() << R"(","flags":)" << unsigned(jl_cache_flags())
       << R"(,"coverage":)" << unsigned(jl_options.code_coverage) << R"(,"records":[)";
    bool profile = jl_options.compile_enabled == JL_OPTIONS_COMPILE_OFF && !jl_options.code_coverage &&
        !jl_options.malloc_log && jl_options.opt_level == 2 && jl_cache_flags() == request.flags;
    unsigned count = 0, emitted = 0;
    for (uint32_t i = 1; i <= jl_wasm_pkg_count(pkg); i++) {
        if (request.ordinal && request.ordinal != i)
            continue;
        Capture capture{pkg, {}};
        auto status = jl_wasm_pkg_describe(pkg, i, &capture.key);
        if (!request.ordinal && status == JL_WASM_PKG_INDEX)
            continue;
        if (count++)
            os << ',';
        os << R"({"ordinal":)" << i;
        auto reason = profile ? identity(status) : "PROFILE";
        if (!reason)
            reason = emitted >= 256 ? "LIMIT" : produce(capture);
        if (reason)
            os << R"(,"reason":")" << reason << '"';
        else {
            write_recipe(os, capture);
            emitted++;
        }
        os << '}';
        if (bytes.size() > 128 * ChunkBudget || count > 8192)
            return;
    }
    os << R"(],"requests":)" << jl_wasm_tier_stats.requests << '}';
    request.result = (char*)malloc(bytes.size());
    if (request.result) {
        memcpy(request.result, bytes.data(), bytes.size());
        request.length = bytes.size();
    }
}
}

// The build host arms one fresh instance before _start, fills only the digest,
// and reads the length-delimited result after exit. No installer is involved.
extern "C" JL_WASM_HOST_EXPORT("pkgimage_capture")
void *jl_wasm_pkgimage_capture(uint32_t ordinal, uint32_t flags)
{
    if (jl_wasm_pkg_hook || request.result || ordinal > 65536)
        return nullptr;
    request.ordinal = ordinal;
    request.flags = flags;
    jl_wasm_pkg_hook = capture_package;
    return &request;
}

}
#endif
