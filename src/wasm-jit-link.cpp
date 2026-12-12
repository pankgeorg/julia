#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"
#include "julia_internal.h"
#include "wasm-host.h"
#include "wasm-jit-link.h"
#include "wasm-jit-object.h"
#include "wasm-jit-template.h"
#include "llvm/Object/Wasm.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/MathExtras.h"

#include <algorithm>
#include <cerrno>
#include <limits>
#include <vector>

using namespace llvm;
using namespace llvm::wasm;
using namespace llvm::object;

#ifdef _P64
#define JL_WASM_TABLE_WORD "i64"
#else
#define JL_WASM_TABLE_WORD "i32"
#endif

extern "C" uintptr_t jl_wasm_jit_table_size();
extern "C" uintptr_t jl_wasm_jit_grow_table(uintptr_t);
extern "C" void jl_wasm_jit_clear_slots(uintptr_t, uintptr_t);

asm(
    ".text\n"
    ".tabletype __indirect_function_table, funcref\n"
    ".globl jl_wasm_jit_table_size\n"
    "jl_wasm_jit_table_size:\n"
    ".functype jl_wasm_jit_table_size () -> (" JL_WASM_TABLE_WORD ")\n"
    "table.size __indirect_function_table\n"
    "end_function\n"
    ".globl jl_wasm_jit_grow_table\n"
    "jl_wasm_jit_grow_table:\n"
    ".functype jl_wasm_jit_grow_table (" JL_WASM_TABLE_WORD ") -> (" JL_WASM_TABLE_WORD ")\n"
    "ref.null_func\n"
    "local.get 0\n"
    "table.grow __indirect_function_table\n"
    "end_function\n"
    ".globl jl_wasm_jit_clear_slots\n"
    "jl_wasm_jit_clear_slots:\n"
    ".functype jl_wasm_jit_clear_slots (" JL_WASM_TABLE_WORD ", " JL_WASM_TABLE_WORD ") -> ()\n"
    "local.get 0\n"
    "ref.null_func\n"
    "local.get 1\n"
    "table.fill __indirect_function_table\n"
    "end_function\n"
);
#undef JL_WASM_TABLE_WORD

namespace jl_wasm_jit {

namespace {
constexpr unsigned Width = 8 * sizeof(uintptr_t);
constexpr ValType Word = Width == 64 ? ValType::I64 : ValType::I32;
constexpr unsigned Limits = Width == 64 ? WASM_LIMITS_FLAG_IS_64 : 0;
constexpr uint32_t InstallIO = 41;

enum class Operation : uint32_t { Probe, Install };

struct Request {
    uint32_t version = InstallVersion;
    Operation op;
    uint32_t width = Width;
    uint32_t slots = 0;
    uint64_t first = 0;
    uint64_t module = 0;
    uint64_t bytes = 0;
    uint32_t bindings = 0;
    uint32_t reserved = 0;
};

struct Binding {
    uint32_t kind;
    uint32_t reserved = 0;
    uint64_t slot = 0;
};

struct Reply {
    uint64_t compile_ns = 0;
    uint64_t instantiate_ns = 0;
};

static_assert(sizeof(Request) == 48 && sizeof(Binding) == 16 && sizeof(Reply) == 16);
static_assert(offsetof(Request, first) == 16 && offsetof(Request, bindings) == 40);

extern "C" JL_WASM_HOST_IMPORT("io")
int32_t jl_wasm_jit_io(uint32_t, const void *, size_t, void *, size_t, uint64_t);

Status transact(Request req, Reply &reply, ArrayRef<Binding> bindings = {})
{
    SmallVector<char, 256> wire;
    req.bindings = bindings.size();
    wire.append(reinterpret_cast<const char *>(&req), reinterpret_cast<const char *>(&req + 1));
    if (!bindings.empty()) {
        auto *body = reinterpret_cast<const char *>(bindings.data());
        wire.append(body, body + bindings.size() * sizeof(Binding));
    }
    const int32_t result = jl_wasm_jit_io(InstallIO, wire.data(), wire.size(), &reply, sizeof(reply), 0);
    if (result == -ENOSYS)
        return Status::Unavailable;
    if (result < 0 || result > static_cast<int32_t>(Status::Protocol))
        return Status::Protocol;
    return static_cast<Status>(result);
}

struct Reservation {
    uint32_t &retired;
    uint32_t count = 0;
    uintptr_t first = 0;
    bool pending = false;

    Status reserve()
    {
        static uint32_t allocated = 0;
        if (count > SlotBudget - allocated)
            return Status::TableFull;
        auto actual = jl_wasm_jit_grow_table(count);
        if (actual == UINTPTR_MAX)
            return Status::TableFull;
        pending = true;
        allocated += count;
        if (actual == first)
            return Status::Ok;
        first = actual;
        return Status::Protocol;
    }

    ~Reservation()
    {
        if (pending) {
            jl_wasm_jit_clear_slots(first, count);
            retired = count;
        }
    }
};

using Bytes = SmallVector<uint8_t, 0>;

void uleb(Bytes &out, uint64_t value)
{
    uint8_t bytes[10];
    auto size = encodeULEB128(value, bytes);
    out.append(bytes, bytes + size);
}

void name(Bytes &out, StringRef s)
{
    uleb(out, s.size());
    out.append(s.bytes_begin(), s.bytes_end());
}

void section(Bytes &out, unsigned kind, ArrayRef<uint8_t> body)
{
    out.push_back(kind);
    uleb(out, body.size());
    out.append(body.begin(), body.end());
}

std::optional<WasmSignature> runtime_signature(StringRef signature)
{
    WasmSignature type;
    if (signature.empty())
        return std::nullopt;
    for (auto item : enumerate(signature)) {
        const bool result = item.index() == 0;
        char c = item.value();
        if (c == '?' && item.index() + 1 == signature.size() && !result)
            break;
        if (c == '.' && item.index() + 1 == signature.size() && !result)
            c = Width == 64 ? 'j' : 'i';
        if (c == 'v' && result)
            continue;
        ValType val;
        switch (c) {
        case 'i': val = ValType::I32; break;
        case 'j': val = ValType::I64; break;
        case 'f': val = ValType::F32; break;
        case 'd': val = ValType::F64; break;
        default: return std::nullopt;
        }
        if (result)
            type.Returns.push_back(val);
        else
            type.Params.push_back(val);
    }
    return type;
}

Status resolve(const Symbols &symbols, StringRef name, const WasmSignature *type, uintptr_t &address)
{
    auto found = symbols.entries.find(name);
    if (found != symbols.entries.end()) {
        const auto &symbol = found->second;
        if (symbol.engine_typed ? !type : bool(symbol.signature) != bool(type) || (type && *symbol.signature != *type))
            return Status::Signature;
        address = symbol.address;
    }
    else {
        jl_static_symbol_info_t info{};
        if (!jl_static_symbol_find(nullptr, name.str().c_str(), &info))
            return Status::Unresolved;
        if (bool(info.is_function) != bool(type))
            return Status::Signature;
        if (type && (!info.signature || runtime_signature(info.signature) != *type))
            return Status::Signature;
        address = reinterpret_cast<uintptr_t>(info.address);
    }
    return address ? Status::Ok : Status::Unresolved;
}

enum class Encoding { UnsignedLEB, SignedLEB, Fixed };
enum class Value { Function, Type, Global, Tag, Table, Slot, Address, Relative };

struct Format {
    Value value;
    Encoding encoding = Encoding::UnsignedLEB;
    unsigned bits = 32;
};

std::optional<Format> reloc_format(uint32_t kind)
{
    using E = Encoding;
    using V = Value;
    switch (kind) {
    case R_WASM_FUNCTION_INDEX_LEB: return Format{V::Function};
    case R_WASM_TYPE_INDEX_LEB: return Format{V::Type};
    case R_WASM_GLOBAL_INDEX_LEB: return Format{V::Global};
    case R_WASM_TAG_INDEX_LEB: return Format{V::Tag};
    case R_WASM_TABLE_NUMBER_LEB: return Format{V::Table};
    case R_WASM_FUNCTION_INDEX_I32: return Format{V::Function, E::Fixed};
    case R_WASM_GLOBAL_INDEX_I32: return Format{V::Global, E::Fixed};
    case R_WASM_TABLE_INDEX_SLEB: return Format{V::Slot, E::SignedLEB};
    case R_WASM_TABLE_INDEX_SLEB64: return Format{V::Slot, E::SignedLEB, 64};
    case R_WASM_TABLE_INDEX_I32: return Format{V::Slot, E::Fixed};
    case R_WASM_TABLE_INDEX_I64: return Format{V::Slot, E::Fixed, 64};
    case R_WASM_MEMORY_ADDR_LEB: return Format{V::Address};
    case R_WASM_MEMORY_ADDR_LEB64: return Format{V::Address, E::UnsignedLEB, 64};
    case R_WASM_MEMORY_ADDR_SLEB: return Format{V::Address, E::SignedLEB};
    case R_WASM_MEMORY_ADDR_SLEB64: return Format{V::Address, E::SignedLEB, 64};
    case R_WASM_MEMORY_ADDR_I32: return Format{V::Address, E::Fixed};
    case R_WASM_MEMORY_ADDR_I64: return Format{V::Address, E::Fixed, 64};
    case R_WASM_MEMORY_ADDR_LOCREL_I32: return Format{V::Relative, E::Fixed};
    case R_WASM_MEMORY_ADDR_LOCREL_I64: return Format{V::Relative, E::Fixed, 64};
    default: return std::nullopt;
    }
}

bool add_address(uint64_t &address, int64_t addend)
{
    if (addend >= 0) {
        if (uint64_t(addend) > std::numeric_limits<uintptr_t>::max() - address)
            return false;
        address += addend;
    }
    else {
        uint64_t amount = uint64_t(0) - uint64_t(addend);
        if (amount > address)
            return false;
        address -= amount;
    }
    return true;
}

bool patch(MutableArrayRef<uint8_t> where, Format format, uint64_t value)
{
    if ((format.bits == 32 && value > UINT32_MAX) || where.empty())
        return false;
    switch (format.encoding) {
    case Encoding::Fixed:
        for (auto &byte : where) {
            byte = value & 0xff;
            value >>= 8;
        }
        return true;
    case Encoding::UnsignedLEB:
    case Encoding::SignedLEB:
        for (size_t i = 0; i < where.size(); ++i)
            if (bool(where[i] & 0x80) != (i + 1 != where.size()))
                return false;
        if (format.encoding == Encoding::UnsignedLEB)
            return encodeULEB128(value, where.data(), where.size()) == where.size();
        return encodeSLEB128(SignExtend64(value, format.bits), where.data(), where.size()) == where.size();
    }
    return false;
}

struct Segment {
    size_t object_offset;
    MutableArrayRef<uint8_t> mapped;
};

struct Layout {
    LinkedCode::Data storage{nullptr, &free};
    SmallVector<Segment, 8> segments;
    size_t size = 0, alignment = 1;
};

Status layout_data(const WasmObjectFile &object, ArrayRef<uint8_t> data_section, Layout &out)
{
    size_t size = 0, alignment = alignof(void *);
    SmallVector<size_t, 8> offsets;
    for (const auto &section : object.dataSegments()) {
        const auto &seg = section.Data;
        if (seg.Alignment > 20 || (seg.LinkingFlags & WASM_SEG_FLAG_TLS) ||
            seg.InitFlags != 0 || !data_section.data())
            return Status::BadObject;
        size_t align = size_t(1) << seg.Alignment;
        alignment = std::max(alignment, align);
        size = alignTo(size, align);
        offsets.push_back(size);
        size += seg.Content.size();
        if (size > ChunkBudget)
            return Status::ChunkLimit;
    }
    if (offsets.empty())
        return Status::Ok;
    out.size = size;
    out.alignment = size ? alignment : 1;
    out.storage.reset(aligned_alloc(alignment, alignTo(std::max(size, size_t(1)), alignment)));
    if (!out.storage)
        return Status::OutOfMemory;
    memset(out.storage.get(), 0, size);
    for (auto [index, section] : enumerate(object.dataSegments())) {
        const auto &input = section.Data.Content;
        auto *mapped = static_cast<uint8_t *>(out.storage.get()) + offsets[index];
        if (!input.empty())
            memcpy(mapped, input.data(), input.size());
        out.segments.push_back({size_t(input.data() - data_section.data()), {mapped, input.size()}});
    }
    return Status::Ok;
}

std::string signature(const WasmSignature &sig)
{
    auto letter = [](ValType type) {
        switch (type) {
        case ValType::I32: return 'i';
        case ValType::I64: return 'j';
        default: return '?';
        }
    };
    std::string text(1, sig.Returns.empty() ? 'v' : sig.Returns.size() == 1 ? letter(sig.Returns[0]) : '?');
    for (auto type : sig.Params)
        text += letter(type);
    return text;
}

struct Linker {
    const WasmObjectFile &object;
    const Symbols &symbols;
    const Layout &layout;
    LinkStats &stats;
    Template *recipe;
    SmallVector<uint32_t, 8> function_imports;
    SmallVector<const WasmSymbol *, 16> object_symbols;
    SmallVector<uintptr_t, 16> imported_slots;
    SmallVector<Binding, 16> bindings;
    Bytes imports;
    unsigned tables = 0;
    unsigned memories = 0;
    unsigned stack = 0;
    unsigned tags = 0;

    void bind(unsigned kind, uint64_t slot = 0)
    {
        name(imports, "jit");
        name(imports, std::to_string(bindings.size()));
        imports.push_back(kind);
        bindings.push_back({kind, 0, slot});
        if (recipe)
            recipe->imports.push_back({kind, UINT32_MAX, {}, {}});
    }

    Status failed_symbol(Status status, StringRef name)
    {
        name = name.take_front(sizeof(stats.symbol) - 1);
        memcpy(stats.symbol, name.data(), name.size());
        return status;
    }

    Status bind_tag(StringRef name, uint32_t type)
    {
        if (name != "__c_longjmp")
            return Status::Unresolved;
        if (type >= object.types().size())
            return Status::BadObject;
        const auto &sig = object.types()[type];
        if (!sig.Returns.empty() || ArrayRef(sig.Params) != ArrayRef<ValType>{Word})
            return Status::Signature;
        if (tags++)
            return Status::BadObject;
        bind(WASM_EXTERNAL_TAG);
        if (recipe)
            recipe->imports.back().type = type;
        imports.push_back(0);
        uleb(imports, type);
        return Status::Ok;
    }

    Status bind_table()
    {
        if (tables++)
            return Status::BadObject;
        bind(WASM_EXTERNAL_TABLE);
        imports.push_back(WASM_TYPE_FUNCREF);
        imports.push_back(Limits);
        uleb(imports, 0);
        return Status::Ok;
    }

    Status bind_imports()
    {
        for (const auto &ref : object.symbols())
            object_symbols.push_back(&object.getWasmSymbol(ref));
        for (const auto &input : object.imports()) {
            switch (input.Kind) {
            case WASM_EXTERNAL_FUNCTION: {
                if (input.Module != "env" || input.SigIndex >= object.types().size())
                    return Status::Unresolved;
                if (recipe) {
                    if (input.Field.contains('\0'))
                        return Status::Unresolved;
                    function_imports.push_back(bindings.size());
                    bind(WASM_EXTERNAL_FUNCTION);
                    auto &import = recipe->imports.back();
                    import.type = input.SigIndex;
                    import.name = input.Field.str();
                    import.signature = signature(object.types()[input.SigIndex]);
                }
                else {
                    uintptr_t slot;
                    Status status = resolve(symbols, input.Field, &object.types()[input.SigIndex], slot);
                    if (status != Status::Ok)
                        return failed_symbol(status, input.Field);
                    imported_slots.push_back(slot);
                    bind(WASM_EXTERNAL_FUNCTION, slot);
                }
                uleb(imports, input.SigIndex);
                break;
            }
            case WASM_EXTERNAL_TABLE: {
                if (input.Field != "__indirect_function_table" || input.Table.ElemType != ValType::FUNCREF)
                    return Status::Unresolved;
                if ((input.Table.Limits.Flags & WASM_LIMITS_FLAG_IS_64) != Limits)
                    return Status::WrongWidth;
                Status status = bind_table();
                if (status != Status::Ok)
                    return status;
                break;
            }
            case WASM_EXTERNAL_MEMORY:
                if (input.Field != "__linear_memory" || memories++)
                    return Status::Unresolved;
                if ((input.Memory.Flags & ~WASM_LIMITS_FLAG_HAS_MAX) != Limits)
                    return Status::WrongWidth;
                bind(WASM_EXTERNAL_MEMORY);
                imports.push_back(Limits);
                uleb(imports, 0);
                break;
            case WASM_EXTERNAL_GLOBAL:
                if (input.Field != "__stack_pointer" || stack++)
                    return Status::Unresolved;
                if (input.Global.Type != static_cast<uint8_t>(Word) || !input.Global.Mutable)
                    return Status::Signature;
                bind(WASM_EXTERNAL_GLOBAL);
                imports.push_back(input.Global.Type);
                imports.push_back(1);
                break;
            case WASM_EXTERNAL_TAG: {
                Status status = bind_tag(input.Field, input.SigIndex);
                if (status != Status::Ok)
                    return status;
                break;
            }
            default:
                return Status::BadObject;
            }
        }
        for (const auto &tag : object.tags()) {
            Status status = bind_tag(tag.SymbolName, tag.SigIndex);
            if (status != Status::Ok)
                return status;
        }
        if (tables == 0)
            return bind_table();
        return Status::Ok;
    }

    Status value(const WasmRelocation &reloc, Value kind, uint64_t first, uint64_t &out)
    {
        if (kind == Value::Type) {
            out = reloc.Index;
            return Status::Ok;
        }
        if (reloc.Index >= object_symbols.size())
            return Status::BadObject;
        const auto &sym = *object_symbols[reloc.Index];
        switch (kind) {
        case Value::Function:
        case Value::Global:
        case Value::Tag:
        case Value::Table:
            if ((kind == Value::Function && !sym.isTypeFunction()) ||
                (kind == Value::Global && !sym.isTypeGlobal()) ||
                (kind == Value::Tag && !sym.isTypeTag()) ||
                (kind == Value::Table && !sym.isTypeTable()))
                return Status::Relocation;
            out = sym.Info.ElementIndex;
            return Status::Ok;
        case Value::Slot: {
            unsigned index = sym.Info.ElementIndex;
            out = index < imported_slots.size() ? imported_slots[index] : first + (index - imported_slots.size());
            return Status::Ok;
        }
        case Value::Address:
        case Value::Relative: {
            if (sym.isUndefined()) {
                uintptr_t addr;
                Status status = resolve(symbols, sym.Info.Name, nullptr, addr);
                if (status != Status::Ok)
                    return failed_symbol(status, sym.Info.Name);
                out = addr;
            }
            else {
                const auto ref = sym.Info.DataRef;
                if (ref.Segment >= layout.segments.size() || ref.Offset > layout.segments[ref.Segment].mapped.size())
                    return Status::BadObject;
                out = reinterpret_cast<uintptr_t>(layout.segments[ref.Segment].mapped.data()) + ref.Offset;
            }
            return add_address(out, reloc.Addend) ? Status::Ok : Status::Relocation;
        }
        case Value::Type:
            llvm_unreachable("type relocation is handled before symbol lookup");
        }
        return Status::Relocation;
    }

    Status record(const WasmRelocation &reloc, Format format, MutableArrayRef<uint8_t> where,
                  bool data, size_t base)
    {
        if (format.bits != Width || data != (format.encoding == Encoding::Fixed) ||
            reloc.Index >= object_symbols.size() || recipe->fixups.size() >= 65536)
            return Status::Relocation;
        const auto &sym = *object_symbols[reloc.Index];
        auto encoding = data ? (format.value == Value::Relative ? Template::PCRel : Template::Fixed)
            : format.encoding == Encoding::SignedLEB ? Template::SLEB : Template::ULEB;
        auto *storage = static_cast<uint8_t *>(layout.storage.get());
        size_t offset = data ? size_t(where.data() - storage) : base + reloc.Offset;
        Template::Fixup f{data ? 3u : 1u, encoding, uint32_t(offset), Template::RootCell, 0, reloc.Addend};
        if (format.value == Value::Slot) {
            if (!sym.isTypeFunction() || reloc.Addend)
                return Status::Relocation;
            unsigned index = sym.Info.ElementIndex;
            if (index < function_imports.size()) {
                f.target = Template::ImportSlot;
                f.index = function_imports[index];
            }
            else {
                f.target = Template::ChunkSlot;
                f.index = index - function_imports.size();
                if (f.index >= object.functions().size())
                    return Status::Relocation;
            }
        }
        else if (!sym.isTypeData()) {
            return Status::Relocation;
        }
        else if (sym.isUndefined()) {
            if (recipe->frame.empty() || sym.Info.Name != recipe->frame || reloc.Addend)
                return Status::Unresolved;
        }
        else {
            const auto ref = sym.Info.DataRef;
            if (ref.Segment >= layout.segments.size() || !layout.size)
                return Status::Relocation;
            auto segment = layout.segments[ref.Segment].mapped;
            if (ref.Offset > segment.size())
                return Status::Relocation;
            f.target = Template::DataAddress;
            f.index = segment.data() - storage + ref.Offset;
            if (f.addend < -int64_t(f.index) || f.addend > int64_t(layout.size - f.index))
                return Status::Relocation;
        }
        if (!patch(where, format, 0))
            return Status::Relocation;
        recipe->fixups.push_back(f);
        return Status::Ok;
    }

    Status relocate(const WasmSection &section, MutableArrayRef<uint8_t> code, uint64_t first, size_t base = 0)
    {
        size_t last = 0;
        for (const auto &reloc : section.Relocations) {
            auto format = reloc_format(reloc.Type);
            if (!format)
                return Status::Relocation;
            if ((format->value == Value::Address || format->value == Value::Slot) && format->bits != Width)
                return Status::WrongWidth;
            const size_t size = format->encoding == Encoding::Fixed ? format->bits / 8 : (format->bits + 6) / 7;
            if (reloc.Offset < last || reloc.Offset > section.Content.size() ||
                size > section.Content.size() - reloc.Offset)
                return Status::BadObject;
            last = reloc.Offset + size;

            MutableArrayRef<uint8_t> where;
            if (section.Type == WASM_SEC_CODE || section.Type == WASM_SEC_GLOBAL) {
                where = code.slice(reloc.Offset, size);
            }
            else {
                auto seg = llvm::partition_point(layout.segments, [&](const Segment &s) {
                    return s.object_offset <= reloc.Offset;
                });
                if (seg == layout.segments.begin())
                    return Status::BadObject;
                --seg;
                size_t offset = reloc.Offset - seg->object_offset;
                if (offset > seg->mapped.size() || size > seg->mapped.size() - offset)
                    return Status::BadObject;
                where = seg->mapped.slice(offset, size);
            }

            if (recipe && (format->value == Value::Address || format->value == Value::Relative ||
                           format->value == Value::Slot)) {
                Status status = record(reloc, *format, where, section.Type == WASM_SEC_DATA, base);
                if (status != Status::Ok)
                    return status;
                continue;
            }

            uint64_t target;
            Status status = value(reloc, format->value, first, target);
            if (status != Status::Ok)
                return status;
            if (format->value == Value::Relative) {
                if (section.Type != WASM_SEC_DATA)
                    return Status::Relocation;
                uint64_t place = reinterpret_cast<uintptr_t>(where.data());
                uint64_t max = uint64_t(1) << (format->bits - 1);
                if (target >= place ? target - place >= max : place - target > max)
                    return Status::Relocation;
                target = target - place;
                if (format->bits == 32)
                    target = uint32_t(target);
            }
            if (!patch(where, *format, target))
                return Status::Relocation;
            ++stats.relocations[reloc.Type];
        }
        return Status::Ok;
    }
};

Status prepare(const WasmObjectFile &object, const Symbols &symbols, ArrayRef<StringRef> entries,
               Reservation &reservation, LinkedCode &out, Bytes &module,
               SmallVectorImpl<Binding> &bindings, LinkStats &stats, Template *recipe = nullptr)
{
    if (!object.isRelocatableObject() || object.isSharedObject() || object.hasUnmodeledTypes() ||
        !object.exports().empty() || !object.tables().empty() || !object.memories().empty() ||
        !object.linkingData().InitFunctions.empty() || !object.linkingData().Comdats.empty())
        return Status::BadObject;
    if (object.getBytesInAddress() != sizeof(uintptr_t))
        return Status::WrongWidth;
    if (object.functions().empty())
        return Status::BadObject;
    if (object.functions().size() > SlotBudget)
        return Status::TableFull;

    const WasmSection *type_section = nullptr, *fun_section = nullptr, *code_section = nullptr;
    const WasmSection *data_section = nullptr, *global_section = nullptr;
    for (const auto &ref : object.sections()) {
        const auto &input = object.getWasmSection(ref);
        switch (input.Type) {
        case WASM_SEC_TYPE: type_section = &input; break;
        case WASM_SEC_FUNCTION: fun_section = &input; break;
        case WASM_SEC_CODE: code_section = &input; break;
        case WASM_SEC_DATA: data_section = &input; break;
        case WASM_SEC_GLOBAL: global_section = &input; break;
        case WASM_SEC_CUSTOM:
        case WASM_SEC_IMPORT:
        case WASM_SEC_TAG:
        case WASM_SEC_ELEM:
        case WASM_SEC_DATACOUNT:
            if (input.Relocations.empty() || input.Type == WASM_SEC_CUSTOM)
                break;
            return Status::Relocation;
        default: return Status::BadObject;
        }
    }
    if (!type_section || !fun_section || !code_section ||
        !type_section->Relocations.empty() || !fun_section->Relocations.empty())
        return Status::BadObject;

    Layout layout;
    Status status = layout_data(object, data_section ? data_section->Content : ArrayRef<uint8_t>{}, layout);
    if (status != Status::Ok)
        return status;
    Linker linker{object, symbols, layout, stats, recipe};
    status = linker.bind_imports();
    if (status != Status::Ok)
        return status;
    if (linker.memories != 1)
        return Status::BadObject;
    if (linker.bindings.size() > (ChunkBudget - sizeof(Request)) / sizeof(Binding))
        return Status::ChunkLimit;
    auto reserve_size = object.functions().size();
    SmallVector<unsigned, 4> offsets;
    for (StringRef entry : entries) {
        auto sym = llvm::find_if(linker.object_symbols, [&](const WasmSymbol *sym) {
            return sym->isTypeFunction() && sym->isDefined() && sym->Info.Name == entry;
        });
        if (sym == linker.object_symbols.end())
            return Status::Unresolved;
        offsets.push_back((*sym)->Info.ElementIndex - object.getNumImportedFunctions());
    }

    // Slots are numbered from the current table end. The table grows only once the final
    // module is complete and within budget; reserve() rejects any other first slot.
    reservation.first = recipe ? 0 : jl_wasm_jit_table_size();
    reservation.count = reserve_size;
    if (!recipe && (reservation.first == 0 || reserve_size > UINTPTR_MAX - reservation.first))
        return Status::TableFull;

    const uint8_t header[] = {0, 'a', 's', 'm', 1, 0, 0, 0};
    module.append(std::begin(header), std::end(header));
    section(module, WASM_SEC_TYPE, type_section->Content);
    Bytes imports;
    uleb(imports, linker.bindings.size());
    imports.append(linker.imports);
    section(module, WASM_SEC_IMPORT, imports);
    section(module, WASM_SEC_FUNCTION, fun_section->Content);
    size_t globals = 0;
    if (global_section) {
        section(module, WASM_SEC_GLOBAL, global_section->Content);
        globals = module.size() - global_section->Content.size();
    }
    Bytes elements;
    uleb(elements, 1);
    uleb(elements, 0);
    elements.push_back(Width == 64 ? WASM_OPCODE_I64_CONST : WASM_OPCODE_I32_CONST);
    size_t base_offset = elements.size();
    uint8_t enc[10];
    unsigned bytes = encodeSLEB128(SignExtend64(reservation.first, Width), enc, recipe ? (Width + 6) / 7 : 0);
    elements.append(enc, enc + bytes);
    elements.push_back(WASM_OPCODE_END);
    uleb(elements, reserve_size);
    for (const auto &fn : object.functions())
        uleb(elements, fn.Index);
    section(module, WASM_SEC_ELEM, elements);
    if (recipe)
        recipe->fixups.push_back({1, Template::SLEB, uint32_t(module.size() - elements.size() + base_offset),
                                  Template::ElementBase, 0, 0});
    section(module, WASM_SEC_CODE, code_section->Content);
    size_t code = module.size() - code_section->Content.size();
    status = linker.relocate(*code_section, MutableArrayRef(module).drop_front(code), reservation.first, code);
    if (status == Status::Ok && data_section)
        status = linker.relocate(*data_section, {}, reservation.first);
    if (status == Status::Ok && global_section)
        status = linker.relocate(*global_section, MutableArrayRef(module).slice(globals, global_section->Content.size()),
                                 reservation.first, globals);
    if (status != Status::Ok)
        return status;
    stats.module_bytes = module.size();
    if (module.size() > ChunkBudget)
        return Status::ChunkLimit;
    for (auto [i, offset] : enumerate(offsets)) {
        if (offset >= object.functions().size())
            return Status::BadObject;
        auto &fn = object.functions()[offset];
        if (recipe) {
            recipe->entries.push_back({offset, signature(object.types()[fn.SigIndex])});
            continue;
        }
        out.entries.try_emplace(entries[i], Symbol{uintptr_t(reservation.first + offset), object.types()[fn.SigIndex]});
    }
    if (recipe) {
        if (layout.alignment > 65536 || linker.bindings.size() > 4096 || recipe->fixups.size() > 65536)
            return Status::ChunkLimit;
        if (global_section)
            llvm::sort(recipe->fixups, [](const auto &a, const auto &b) {
                return a.area == b.area ? a.offset < b.offset : a.area < b.area;
            });
        recipe->slots = reserve_size;
        recipe->alignment = layout.alignment;
        auto *data = static_cast<uint8_t *>(layout.storage.get());
        if (layout.size)
            recipe->data.append(data, data + layout.size);
        return Status::Ok;
    }
    bindings.append(linker.bindings);
    out.data = std::move(layout.storage);
    return reservation.reserve();
}
}

Status make_template(ArrayRef<char> bytes, ArrayRef<StringRef> entries, Template &result)
{
    if (bytes.size() > ChunkBudget)
        return Status::ChunkLimit;
    Status status = object_input::validate(bytes);
    if (status != Status::Ok)
        return status;
    Error error = Error::success();
    WasmObjectFile object({StringRef(bytes.data(), bytes.size()), "package object"}, error);
    if (error) {
        consumeError(std::move(error));
        return Status::BadObject;
    }
    LinkStats stats;
    Reservation reservation{stats.retired_slots};
    SmallVector<Binding, 0> bindings;
    LinkedCode unused;
    return prepare(object, {}, entries, reservation, unused, result.module, bindings, stats, &result);
}

Status host_available()
{
    Reply reply;
    return transact({InstallVersion, Operation::Probe}, reply);
}

Status link(ArrayRef<char> bytes, const Symbols &symbols, ArrayRef<StringRef> entries,
            LinkedCode &code, LinkStats &stats, function_ref<bool()> publishable)
{
    uint64_t start = jl_hrtime();
    stats = {};
    stats.object_bytes = bytes.size();
    if (symbols.version != SymbolMapVersion)
        return Status::Protocol;
    if (bytes.size() > ChunkBudget)
        return Status::ChunkLimit;

    Status status = object_input::validate(bytes);
    if (status != Status::Ok)
        return status;

    Error error = Error::success();
    WasmObjectFile object({StringRef(bytes.data(), bytes.size()), "runtime object"}, error);
    if (error) {
        std::string message = toString(std::move(error));
        return StringRef(message).contains("invalid relocation type") ? Status::Relocation : Status::BadObject;
    }
    // The engine-limits object checks apply here, before table reservation.
    Bytes module;
    SmallVector<Binding, 16> bindings;
    Reservation reservation{stats.retired_slots};
    LinkedCode prepared;
    status = prepare(object, symbols, entries, reservation, prepared, module, bindings, stats);
    stats.prepare_ns = jl_hrtime() - start;
    if (status != Status::Ok)
        return status;

    Reply reply;
    status = transact({InstallVersion, Operation::Install, Width, reservation.count,
                       reservation.first, reinterpret_cast<uintptr_t>(module.data()), module.size()}, reply, bindings);
    stats.host_compile_ns = reply.compile_ns;
    stats.host_instantiate_ns = reply.instantiate_ns;
    if (status == Status::Ok && publishable && !publishable())
        status = Status::World;
    if (status == Status::Ok) {
        reservation.pending = false;
        code = std::move(prepared);
    }
    return status;
}

const char *status_message(Status status)
{
    switch (status) {
    case Status::Ok: return "WASI runtime compilation succeeded";
    case Status::Unavailable: return "WASI runtime compilation requires host code installation (version 1)";
    case Status::BadObject: return "invalid WASI runtime object";
    case Status::WrongWidth: return "WASI runtime object width mismatch";
    case Status::ChunkLimit: return "WASI runtime object exceeds chunk budget";
    case Status::Relocation: return "unsupported or invalid WASI runtime relocation";
    case Status::Unresolved: return "unresolved WASI runtime symbol";
    case Status::Signature: return "WASI runtime symbol signature mismatch";
    case Status::TableFull: return "WASI runtime code table exhausted";
    case Status::Compile: return "host could not compile WASI runtime module";
    case Status::Instantiate: return "host could not instantiate WASI runtime module";
    case Status::Protocol: return "invalid WASI runtime installation contract";
    case Status::OutOfMemory: return "WASI runtime data allocation failed";
    case Status::NoIR: return "inference did not retain IR for WASI runtime compilation";
    case Status::Unsupported: return "unsupported WASI runtime compilation input";
    case Status::World: return "WASI runtime compile world is outside the CodeInstance validity interval";
    case Status::Busy: return "WASI runtime compiler is already active";
    case Status::Stack: return "no contained stack for WASI runtime compilation";
    }
    return "unknown WASI runtime compilation status";
}

}

#endif
