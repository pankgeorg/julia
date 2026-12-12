// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"
#include "julia_internal.h"
#include "wasm-jit-link.h"
#include <inttypes.h>
#include <time.h>

using namespace llvm;
using namespace jl_wasm_jit;

static const unsigned char valid[] = {
#embed "control.o"
};
static const unsigned char wrong_width[] = {
#embed "other-width.o"
};
static const unsigned char unknown_reloc[] = {
#embed "unknown-reloc.o"
};

static const unsigned char truncated[] = {
#embed "truncated.o"
};
static const unsigned char bad_subsection[] = {
#embed "bad-subsection.o"
};
static const unsigned char bad_reloc_index[] = {
#embed "bad-reloc-index.o"
};

static const unsigned char oversized_module[] = {
#embed "oversized-module.o"
};

extern "C" uintptr_t jl_wasm_jit_table_size();

extern "C" uint64_t jl_hrtime()
{
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * UINT64_C(1000000000) + now.tv_nsec;
}

extern "C" int jl_static_symbol_find(void *, const char *, jl_static_symbol_info_t *)
{
    return 0;
}

static int fixture_runtime(int x)
{
    return x + 1;
}

static int fixture_data = 1;

static void require(bool condition, const char *description)
{
    if (!condition) {
        fprintf(stderr, "link control: %s\n", description);
        abort();
    }
}

static void rejected(ArrayRef<char> object, const Symbols &symbols, Status expected, bool rewritten = false)
{
    LinkedCode code;
    LinkStats stats;
    auto before = jl_wasm_jit_table_size();
    auto status = link(object, symbols, {"fixture_entry"}, code, stats);
    printf("rejection %d expected=%d %s (%s) object=%zu module=%zu\n", int(status), int(expected),
           status_message(status), stats.symbol, stats.object_bytes, stats.module_bytes);
    require(status == expected && code.entries.empty() && code.data == nullptr, "expected unpublished failure");
    if (expected == Status::Unresolved) {
        require(strcmp(stats.symbol, "fixture_data") == 0, "unexpected unresolved symbol");
        require(stats.module_bytes == 0, "failed relocation counted module bytes");
    }
    if (expected == Status::Instantiate)
        require(stats.module_bytes > 0, "host rejection lost module bytes");
    require(stats.retired_slots == (expected == Status::Instantiate ? 2 : 0), "unexpected retired slots");
    require(jl_wasm_jit_table_size() == before + stats.retired_slots, "unexpected table growth");
    if (rewritten) {
        require(stats.object_bytes <= ChunkBudget && stats.module_bytes > ChunkBudget, "rewritten module did not exceed budget");
        printf("rewritten limit object=%zu module=%zu\n", stats.object_bytes, stats.module_bytes);
    }
}

template<size_t N>
static ArrayRef<char> bytes(const unsigned char (&data)[N])
{
    return {reinterpret_cast<const char *>(data), N};
}

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    using wasm::ValType;
    using wasm::WasmSignature;
    Symbols symbols;
    symbols.entries.try_emplace("fixture_data", Symbol{reinterpret_cast<uintptr_t>(&fixture_data), std::nullopt});
    symbols.entries.try_emplace("fixture_runtime", Symbol{reinterpret_cast<uintptr_t>(&fixture_runtime),
                                WasmSignature({ValType::I32}, {ValType::I32})});
    require(host_available() == Status::Ok, "host does not implement installation");

    if (argc > 1 && strcmp(argv[1], "exhausted") == 0) {
        rejected(bytes(valid), symbols, Status::TableFull);
        return 0;
    }
    rejected(bytes(wrong_width), symbols, Status::WrongWidth);
    rejected(bytes(unknown_reloc), symbols, Status::Relocation);
    rejected(bytes(truncated), symbols, Status::BadObject);
    rejected(bytes(bad_subsection), symbols, Status::BadObject);
    rejected(bytes(bad_reloc_index), symbols, Status::BadObject);
    const std::vector<char> oversized(ChunkBudget + 1);
    rejected(oversized, symbols, Status::ChunkLimit);
    rejected(bytes(oversized_module), symbols, Status::ChunkLimit, true);
    Symbols unresolved = symbols;
    unresolved.entries.erase("fixture_data");
    rejected(bytes(valid), unresolved, Status::Unresolved);
    Symbols wrong_type = symbols;
    wrong_type.entries["fixture_runtime"].signature = WasmSignature({ValType::I32}, {ValType::I64});
    rejected(bytes(valid), wrong_type, Status::Signature);
    if (argc > 1 && strcmp(argv[1], "retry") == 0)
        rejected(bytes(valid), symbols, Status::Instantiate);
    {
        LinkedCode code;
        LinkStats stats;
        auto before = jl_wasm_jit_table_size();
        auto status = link(bytes(valid), symbols, {"fixture_entry"}, code, stats, [] { return false; });
        printf("stale publication %d %s retired=%u\n", int(status), status_message(status), stats.retired_slots);
        require(status == Status::World && code.entries.empty() && code.data == nullptr, "stale code was published");
        require(stats.retired_slots == 2 && jl_wasm_jit_table_size() == before + 2, "stale slots were not retired");
    }

    LinkedCode code;
    LinkStats stats;
    auto status = link(bytes(valid), symbols, {"fixture_entry"}, code, stats);
    if (status != Status::Ok)
        fprintf(stderr, "%s\n", status_message(status));
    require(status == Status::Ok && code.data != nullptr, "valid object did not install");
    auto slot = code.entries.find("fixture_entry")->second.address;
    auto entry = reinterpret_cast<int (*)(int)>(slot);
    require(entry(39) == 42, "wrong initial result");
    fixture_data = 4;
    require(entry(39) == 45, "wrong result after changing guest data");
    printf("control width=%zu slot=%" PRIuPTR " object=%zu module=%zu prepare_ns=%" PRIu64
           " host_compile_ns=%" PRIu64 " instantiate_ns=%" PRIu64 "\n",
           sizeof(uintptr_t) * 8, slot, stats.object_bytes, stats.module_bytes, stats.prepare_ns,
           stats.host_compile_ns, stats.host_instantiate_ns);
    for (unsigned kind = 0; kind < std::size(stats.relocations); ++kind)
        if (stats.relocations[kind])
            printf("reloc %s %u\n", wasm::relocTypetoString(kind).data(), stats.relocations[kind]);
    return 0;
}
