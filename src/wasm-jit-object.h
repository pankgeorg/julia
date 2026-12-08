#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_WASM_JIT_OBJECT_H
#define JL_WASM_JIT_OBJECT_H

#include "wasm-jit-link.h"
#include "llvm/Object/Wasm.h"
#include "llvm/Support/LEB128.h"

namespace jl_wasm_jit {
namespace object_input {
using namespace llvm;
using namespace llvm::wasm;

// LLVM's object reader assumes its input has already been framed and bounded.
struct Reader {
    ArrayRef<uint8_t> bytes;
    bool ok = true;

    ArrayRef<uint8_t> take(size_t n)
    {
        if (n > bytes.size()) {
            ok = false;
            return {};
        }
        auto item = bytes.take_front(n);
        bytes = bytes.drop_front(n);
        return item;
    }

    unsigned byte()
    {
        auto item = take(1);
        return item.empty() ? 0 : item.front();
    }

    template<bool Signed = false>
    uint64_t leb(unsigned bits = 32)
    {
        if (!ok || bytes.empty()) {
            ok = false;
            return 0;
        }
        unsigned n = 0;
        const char *error = nullptr;
        auto end = bytes.data() + std::min(bytes.size(), size_t((bits + 6) / 7));
        uint64_t value = Signed ? uint64_t(decodeSLEB128(bytes.data(), &n, end, &error))
                                : decodeULEB128(bytes.data(), &n, end, &error);
        (void)take(n);
        if (error || (bits == 32 && (Signed ? int64_t(value) != int32_t(value) : value > UINT32_MAX))) {
            ok = false;
            return 0;
        }
        return value;
    }

    StringRef name()
    {
        auto item = take(leb());
        return {reinterpret_cast<const char *>(item.data()), item.size()};
    }

    ArrayRef<uint8_t> payload() { return take(leb()); }
    bool done() const { return ok && bytes.empty(); }

    template<typename Read>
    bool records(size_t minimum, Read read)
    {
        uint32_t n = leb();
        if (!ok || n > bytes.size() / minimum)
            return false;
        for (uint32_t i = 0; i < n; ++i)
            if (!read() || !ok)
                return false;
        return true;
    }
};

inline bool value_type(unsigned type)
{
    switch (type) {
    case WASM_TYPE_I32: case WASM_TYPE_I64: case WASM_TYPE_F32: case WASM_TYPE_F64:
    case WASM_TYPE_V128: case WASM_TYPE_FUNCREF: case WASM_TYPE_EXTERNREF: case WASM_TYPE_EXNREF:
        return true;
    default:
        return false;
    }
}

inline bool limits(Reader &r)
{
    unsigned flags = r.leb();
    if (flags & ~(WASM_LIMITS_FLAG_HAS_MAX | WASM_LIMITS_FLAG_IS_64))
        return false;
    unsigned bits = flags & WASM_LIMITS_FLAG_IS_64 ? 64 : 32;
    uint64_t min = r.leb(bits);
    return !(flags & WASM_LIMITS_FLAG_HAS_MAX) || r.leb(bits) >= min;
}

inline bool init(Reader &r, uint32_t globals, uint32_t functions)
{
    switch (r.byte()) {
    case WASM_OPCODE_I32_CONST: r.leb<true>(); break;
    case WASM_OPCODE_I64_CONST: r.leb<true>(64); break;
    case WASM_OPCODE_F32_CONST: (void)r.take(4); break;
    case WASM_OPCODE_F64_CONST: (void)r.take(8); break;
    case WASM_OPCODE_GLOBAL_GET: if (r.leb() >= globals) return false; break;
    case WASM_OPCODE_REF_FUNC: if (r.leb() >= functions) return false; break;
    case WASM_OPCODE_REF_NULL: if (!value_type(r.leb())) return false; break;
    default: return false;
    }
    return r.byte() == WASM_OPCODE_END && r.ok;
}

struct ObjectInput {
    uint32_t types = 0;
    uint32_t imports[5] = {};
    uint32_t functions = 0, globals = 0, tags = 0;
    SmallVector<uint32_t, 8> segments;
    uint32_t sections = 0, symbols = 0;
    bool linking = false;

    uint32_t function_count() const { return imports[WASM_EXTERNAL_FUNCTION] + functions; }
    uint32_t global_count() const { return imports[WASM_EXTERNAL_GLOBAL] + globals; }

    bool import(Reader &r)
    {
        r.name();
        r.name();
        unsigned kind = r.byte();
        if (kind >= std::size(imports))
            return false;
        ++imports[kind];
        switch (kind) {
        case WASM_EXTERNAL_FUNCTION: return r.leb() < types;
        case WASM_EXTERNAL_TABLE: return value_type(r.leb()) && limits(r);
        case WASM_EXTERNAL_MEMORY: return limits(r);
        case WASM_EXTERNAL_GLOBAL: return value_type(r.byte()) && r.leb() <= 1;
        case WASM_EXTERNAL_TAG: return r.byte() == 0 && r.leb() < types;
        }
        return false;
    }

    bool symbol(Reader &r)
    {
        unsigned kind = r.byte();
        unsigned flags = r.leb();
        bool defined = !(flags & WASM_SYMBOL_UNDEFINED);
        uint32_t imported, total;
        switch (kind) {
        case WASM_SYMBOL_TYPE_FUNCTION: imported = imports[WASM_EXTERNAL_FUNCTION]; total = function_count(); break;
        case WASM_SYMBOL_TYPE_GLOBAL: imported = imports[WASM_EXTERNAL_GLOBAL]; total = global_count(); break;
        case WASM_SYMBOL_TYPE_TABLE: imported = total = imports[WASM_EXTERNAL_TABLE]; break;
        case WASM_SYMBOL_TYPE_TAG: imported = imports[WASM_EXTERNAL_TAG]; total = imported + tags; break;
        case WASM_SYMBOL_TYPE_SECTION: return r.leb() < sections;
        case WASM_SYMBOL_TYPE_DATA: {
            r.name();
            if (!defined)
                return r.ok;
            uint32_t seg = r.leb();
            uint64_t offset = r.leb(64);
            uint64_t size = r.leb(64);
            return seg < segments.size() && offset <= segments[seg] && size <= segments[seg] - offset;
        }
        default: return false;
        }
        uint32_t index = r.leb();
        if (index >= total || defined != (index >= imported))
            return false;
        if (defined || (flags & WASM_SYMBOL_EXPLICIT_NAME))
            r.name();
        return r.ok;
    }

    bool linking_section(Reader &r)
    {
        if (linking || r.leb() != WasmMetadataVersion)
            return false;
        linking = true;
        bool seen_symbols = false;
        while (r.ok && !r.bytes.empty()) {
            unsigned kind = r.byte();
            Reader sub{r.payload()};
            switch (kind) {
            case WASM_SYMBOL_TABLE:
                if (seen_symbols || !sub.records(3, [&] { ++symbols; return symbol(sub); }))
                    return false;
                seen_symbols = true;
                break;
            case WASM_SEGMENT_INFO: {
                uint32_t count = 0;
                if (!sub.records(3, [&] {
                        sub.name(); sub.leb(); sub.leb();
                        return ++count <= segments.size();
                    }))
                    return false;
                break;
            }
            case WASM_INIT_FUNCS: case WASM_COMDAT_INFO:
                if (sub.leb() != 0)
                    return false;
                break;
            default:
                continue;
            }
            if (!sub.done())
                return false;
        }
        return r.ok;
    }

    Status relocations(Reader &r)
    {
        if (!linking || r.leb() >= sections)
            return Status::BadObject;
        uint32_t n = r.leb();
        if (!r.ok || n > r.bytes.size() / 3)
            return Status::BadObject;
        while (n--) {
            uint32_t kind = r.leb();
            r.leb(); // Section offset
            uint32_t index = r.leb();
            if (!r.ok)
                return Status::BadObject;
            if (kind > R_WASM_MEMORY_ADDR_LOCREL_I64)
                return Status::Relocation;
            if (index >= (kind == R_WASM_TYPE_INDEX_LEB ? types : symbols))
                return Status::BadObject;
            switch (kind) {
            case R_WASM_MEMORY_ADDR_LEB: case R_WASM_MEMORY_ADDR_SLEB: case R_WASM_MEMORY_ADDR_I32:
            case R_WASM_MEMORY_ADDR_REL_SLEB: case R_WASM_MEMORY_ADDR_TLS_SLEB: case R_WASM_MEMORY_ADDR_LOCREL_I32:
            case R_WASM_FUNCTION_OFFSET_I32: case R_WASM_SECTION_OFFSET_I32:
                r.leb<true>();
                break;
            case R_WASM_MEMORY_ADDR_LEB64: case R_WASM_MEMORY_ADDR_SLEB64: case R_WASM_MEMORY_ADDR_I64:
            case R_WASM_MEMORY_ADDR_REL_SLEB64: case R_WASM_MEMORY_ADDR_TLS_SLEB64: case R_WASM_MEMORY_ADDR_LOCREL_I64:
            case R_WASM_FUNCTION_OFFSET_I64:
                r.leb<true>(64);
                break;
            }
        }
        return r.done() ? Status::Ok : Status::BadObject;
    }

    bool code(Reader &r)
    {
        Reader body{r.payload()};
        if (!body.records(2, [&] { body.leb(); return value_type(body.byte()); }))
            return false;
        return !body.bytes.empty() && body.bytes.back() == WASM_OPCODE_END;
    }

    bool elements(Reader &r)
    {
        uint32_t flags = r.leb();
        if (flags > 7 || imports[WASM_EXTERNAL_TABLE] == 0)
            return false;
        if (!(flags & 1)) {
            if ((flags & 2) && r.leb() >= imports[WASM_EXTERNAL_TABLE])
                return false;
            if (!init(r, global_count(), function_count()))
                return false;
        }
        if ((flags & 3) && ((flags & 4) ? !value_type(r.leb()) : r.leb() != 0))
            return false;
        return r.records(1, [&] {
            return flags & 4 ? init(r, global_count(), function_count()) : r.leb() < function_count();
        });
    }

    bool standard(unsigned kind, Reader &r)
    {
        switch (kind) {
        case WASM_SEC_TYPE:
            return r.records(3, [&] {
                ++types;
                return r.byte() == WASM_TYPE_FUNC && r.records(1, [&] { return value_type(r.byte()); }) &&
                       r.records(1, [&] { return value_type(r.byte()); });
            });
        case WASM_SEC_IMPORT: return r.records(3, [&] { return import(r); });
        case WASM_SEC_FUNCTION: return r.records(1, [&] { ++functions; return r.leb() < types; });
        case WASM_SEC_GLOBAL:
            return r.records(3, [&] {
                bool valid = value_type(r.leb()) && r.leb() <= 1 && init(r, global_count(), function_count());
                ++globals;
                return valid;
            });
        case WASM_SEC_TAG: return r.records(2, [&] { ++tags; return r.byte() == 0 && r.leb() < types; });
        case WASM_SEC_ELEM: return r.records(2, [&] { return elements(r); });
        case WASM_SEC_CODE: {
            uint32_t count = 0;
            return r.records(2, [&] { return ++count <= functions && code(r); }) && count == functions;
        }
        case WASM_SEC_DATA:
            return r.records(3, [&] {
                if (r.leb() != 0 || !init(r, global_count(), function_count()))
                    return false;
                segments.push_back(r.payload().size());
                return true;
            });
        case WASM_SEC_DATACOUNT: return r.leb() <= ChunkBudget;
        default: return false;
        }
    }

    bool metadata(StringRef name, Reader &r)
    {
        if (name == "linking")
            return linking_section(r);
        if (name == "dylink" || name == "dylink.0")
            return false;
        if (name == "name") {
            while (r.ok && !r.bytes.empty()) {
                unsigned kind = r.byte();
                Reader sub{r.payload()};
                uint32_t limit;
                switch (kind) {
                case WASM_NAMES_FUNCTION: limit = function_count(); break;
                case WASM_NAMES_GLOBAL: limit = global_count(); break;
                case WASM_NAMES_DATA_SEGMENT: limit = segments.size(); break;
                default: continue;
                }
                if (!sub.records(2, [&] { return sub.leb() < limit && !sub.name().empty(); }) || !sub.done())
                    return false;
            }
            return r.ok;
        }
        if (name == "producers")
            return r.records(2, [&] {
                r.name();
                return r.records(2, [&] { r.name(); r.name(); return r.ok; });
            }) && r.done();
        if (name == "target_features")
            return r.records(2, [&] { r.byte(); r.name(); return r.ok; }) && r.done();
        return true;
    }
};

inline Status validate(ArrayRef<char> bytes)
{
    Reader r{{reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()}};
    auto header = r.take(8);
    if (!r.ok || StringRef(reinterpret_cast<const char *>(header.data()), header.size()) != StringRef("\0asm\1\0\0\0", 8))
        return Status::BadObject;
    ObjectInput object;
    object::WasmSectionOrderChecker order;
    while (r.ok && !r.bytes.empty()) {
        unsigned kind = r.byte();
        Reader section{r.payload()};
        if (!r.ok || section.bytes.empty() || kind > WASM_SEC_TAG)
            return Status::BadObject;
        StringRef name = kind == WASM_SEC_CUSTOM ? section.name() : StringRef();
        if (!section.ok || !order.isValidSectionOrder(kind, name))
            return Status::BadObject;
        if (kind != WASM_SEC_CUSTOM) {
            if (!object.standard(kind, section) || !section.done())
                return Status::BadObject;
        }
        else if (name.starts_with("reloc.")) {
            auto status = object.relocations(section);
            if (status != Status::Ok)
                return status;
        }
        else if (!object.metadata(name, section)) {
            return Status::BadObject;
        }
        ++object.sections;
    }
    return r.done() && object.linking ? Status::Ok : Status::BadObject;
}

}
}
#endif
#endif
