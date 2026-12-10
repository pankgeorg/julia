// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "aotcompile.h"
#include "jitlayers.h"
#include "julia_version.h"
#include "llvm-runtime-layout.h"
#include "passes.h"
#include "serialize.h"
#include "wasm-limits.h"

#include <array>
#include <cstdlib>
#include <llvm/ADT/StringExtras.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/ADT/StringSwitch.h>
#include <llvm/Demangle/Demangle.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/IR/DiagnosticInfo.h>
#include <llvm/IR/DiagnosticPrinter.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/MCSubtargetInfo.h>
#include <llvm/Object/Archive.h>
#include <llvm/Object/Wasm.h>
#include <llvm/Support/ErrorHandling.h>
#include <llvm/Support/FileOutputBuffer.h>
#include <llvm/Support/Endian.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/FormatVariadic.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/LEB128.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

using namespace llvm;

namespace {

constexpr StringLiteral manifestName = "manifest.json";
constexpr StringLiteral bindingSection = "julia.image.member";
constexpr StringLiteral memberInitName = "jl_image_member_init";
constexpr StringLiteral heapChecksumFlag = "julia.image.checksum";
constexpr StringLiteral unpackerName = "jl_image_unpack_split";
constexpr StringLiteral splitHeapRequired =
    ": WASI requires the heap written separately (jl_image_unpack_split) and linked as data";
// The raw heap is the last member; in the producer input digest it is named by its role,
// not by the path it was read from.
constexpr StringLiteral heapStem = "heap";
constexpr StringLiteral heapInputName = "sysimg.ji";
constexpr int manifestVersion = 3;
ExitOnError check("julia-image: ");
SmallString<128> stagingDirectory;
StringRef currentMember;

void removeStagingDirectory()
{
    if (!stagingDirectory.empty())
        sys::fs::remove_directories(stagingDirectory);
}

void require(bool condition, const Twine &message)
{
    if (!condition)
        check(createStringError(inconvertibleErrorCode(), message));
}

std::string memberStem(size_t index, size_t count)
{
    if (index < count - 2)
        return ("text#" + Twine(index)).str();
    return index == count - 2 ? "metadata" : "sysimg";
}

std::string unoptimizedName(StringRef stem)
{
    auto [role, shard] = stem.split('#');
    return (role + "_unopt" + (shard.empty() ? Twine() : "#" + Twine(shard)) + ".bc").str();
}

std::string outputPath(StringRef directory, StringRef name)
{
    SmallString<128> path(directory);
    sys::path::append(path, name);
    return std::string(path);
}

void writeOutput(StringRef directory, StringRef name, StringRef contents)
{
    auto output = check(FileOutputBuffer::create(outputPath(directory, name), contents.size()));
    llvm::copy(contents, output->getBufferStart());
    check(output->commit());
}

std::string sha256(StringRef contents)
{
    return toHex(SHA256::hash(arrayRefFromStringRef(contents)), /*LowerCase=*/true);
}

// The header of a heap written by jl_create_system_image (staticdata_utils.c, write_header),
// as the WebAssembly runtime of the given width reads it (jl_read_verify_header): little-endian,
// a system image written separately from its code, payload at the alignment the runtime
// requires of the linked heap.
struct HeapHeader {
    uint32_t checksum;
    uint64_t datastart;
    uint64_t dataend;
};

// The operating-system name a runtime built for the target writes (JL_BUILD_UNAME, from
// the build's OS, which is WASI for wasm32/wasm64-unknown-wasip1).
StringRef targetUname(const Triple &triple)
{
    require(triple.isWasm() && triple.getOS() == Triple::WASIp1, "heap: no runtime name for " + triple.str());
    return "WASI";
}

HeapHeader parseHeap(StringRef heap, const Triple &triple, unsigned width)
{
    StringRef magic(JI_MAGIC);
    size_t pos = 0;
    auto need = [&](size_t bytes) {
        require(heap.size() - pos >= bytes, "heap: truncated header");
    };
    auto string = [&]() {
        size_t end = heap.find('\0', pos);
        require(end != StringRef::npos, "heap: truncated header");
        StringRef value = heap.slice(pos, end);
        pos = end + 1;
        return value;
    };
    need(magic.size() + 5);
    require(heap.starts_with(magic), "heap: not a Julia image");
    pos = magic.size();
    require(support::endian::read16le(heap.data() + pos) == JI_FORMAT_VERSION,
            "heap: image format version " + Twine(support::endian::read16le(heap.data() + pos)) +
                " is not this runtime's " + Twine(JI_FORMAT_VERSION));
    pos += 2;
    require(support::endian::read16le(heap.data() + pos) == JI_BOM, "heap: byte order disagrees with WebAssembly");
    pos += 2;
    require(uint8_t(heap[pos++]) == width / 8, "heap: pointer size disagrees with requested target");
    require(string() == targetUname(triple), "heap: written by a runtime for another operating system");
    require(string() == triple.getArchName(), "heap: written by a runtime for another architecture");
    require(string() == JULIA_VERSION_STRING, "heap: written by another Julia version");
    require(string() == jl_gc_image_abi(), "heap: written by a runtime with another garbage collector ABI");
    need(4 + 4 + 8 + 8);
    uint32_t flags = support::endian::read32le(heap.data() + pos);
    require((flags & JI_FLAG_SPLIT) && !(flags & (JI_FLAG_PKGIMAGE | JI_FLAG_NO_NATIVE)),
            "heap: expected a system image heap written separately from its code (--output-ji)");
    HeapHeader header;
    header.checksum = support::endian::read32le(heap.data() + pos + 4);
    header.datastart = support::endian::read64le(heap.data() + pos + 8);
    header.dataend = support::endian::read64le(heap.data() + pos + 16);
    pos += 24;
    require(header.datastart >= pos && header.datastart <= header.dataend && header.dataend == heap.size() &&
                header.datastart % JL_WASM_CACHE_BYTE_ALIGNMENT == 0,
            "heap: data bounds are invalid");
    require(jl_crc32c(0, heap.data() + header.datastart, header.dataend - header.datastart) == header.checksum,
            "heap: data does not match the checksum in its header");
    return header;
}

std::array<uint8_t, 32> inputSetDigest(ArrayRef<MemoryBufferRef> inputs)
{
    SHA256 hash;
    hash.update("julia-image-input-set-v1\n");
    auto append = [&](StringRef bytes) {
        std::array<uint8_t, 8> size;
        support::endian::write64le(size.data(), bytes.size());
        hash.update(size);
        hash.update(bytes);
    };
    for (auto input : inputs) {
        append(input.getBufferIdentifier());
        append(input.getBuffer());
    }
    return hash.final();
}

bool isLowerHex(StringRef value, unsigned digits)
{
    return value.size() == digits && llvm::all_of(value, [](char c) {
        return isDigit(c) || (c >= 'a' && c <= 'f');
    });
}

uint64_t parseFingerprint(StringRef value, const Twine &message)
{
    uint64_t hash = 0;
    require(isLowerHex(value, 16) && !value.getAsInteger(16, hash), message);
    return hash;
}

uint64_t readFingerprint(StringRef path)
{
    auto file = check(errorOrToExpected(MemoryBuffer::getFile(path)));
    return parseFingerprint(file->getBuffer().trim(), path + ": invalid runtime-layout fingerprint file");
}

std::string memberBinding(const json::Value &header, size_t index, size_t count)
{
    return formatv("{0}:{1}:{2}\n", index, count, header).str();
}

bool isWasiP1(const Triple &triple)
{
    return triple.isWasm() && triple.getOS() == Triple::WASIp1;
}

bool hasWasmFeature(const object::WasmObjectFile &object, StringRef name)
{
    return llvm::any_of(object.getTargetFeatures(), [&](const wasm::WasmFeatureEntry &feature) {
        return feature.Prefix == '+' && feature.Name == name;
    });
}

const object::WasmSymbol *findSymbol(ArrayRef<const object::WasmSymbol *> symbols, StringRef name)
{
    auto it = llvm::find_if(symbols, [&](const auto *symbol) { return symbol->Info.Name == name; });
    return it == symbols.end() ? nullptr : *it;
}

ArrayRef<uint8_t> definedData(const object::WasmObjectFile &object, ArrayRef<const object::WasmSymbol *> symbols,
                              StringRef symbolName, StringRef name)
{
    const auto *symbol = findSymbol(symbols, symbolName);
    require(symbol && symbol->isTypeData() && symbol->isDefined(), name + ": " + symbolName + " is not defined");
    auto ref = symbol->Info.DataRef;
    require(ref.Segment < object.dataSegments().size(), name + ": invalid image data segment");
    auto content = object.dataSegments()[ref.Segment].Data.Content;
    require(ref.Offset <= content.size() && ref.Size <= content.size() - ref.Offset,
            name + ": invalid image data symbol bounds");
    return content.slice(ref.Offset, ref.Size);
}

// The sysimg member names the heap only through jl_image_unpack, which must be the split
// unpacker; the heap itself is the separate heap member.
void verifySplitHeapReference(const object::WasmObjectFile &object,
                              ArrayRef<const object::WasmSymbol *> symbols, unsigned width, StringRef name)
{
    for (StringRef heapSymbol : {StringRef("jl_system_image_data"), StringRef("jl_system_image_size")}) {
        const auto *symbol = findSymbol(symbols, heapSymbol);
        require(!symbol || symbol->isUndefined(), name + ": defines " + heapSymbol + splitHeapRequired);
    }
    require(definedData(object, symbols, "jl_system_image_checksum", name).size() == 4,
            name + ": invalid heap checksum size");
    require(definedData(object, symbols, "jl_image_unpack", name).size() == width / 8,
            name + ": invalid unpacker size");
    const auto *unpack = findSymbol(symbols, "jl_image_unpack");
    auto ref = unpack->Info.DataRef;
    uint64_t offset = object.dataSegments()[ref.Segment].SectionOffset + ref.Offset;
    auto type = width == 64 ? wasm::R_WASM_TABLE_INDEX_I64 : wasm::R_WASM_TABLE_INDEX_I32;
    unsigned references = 0;
    for (const auto &section : object.sections()) {
        const auto &wasmSection = object.getWasmSection(section);
        if (wasmSection.Type != wasm::WASM_SEC_DATA)
            continue;
        for (const auto &reloc : wasmSection.Relocations) {
            if (reloc.Offset != offset)
                continue;
            ++references;
            require(reloc.Type == type && reloc.Index < symbols.size() &&
                        symbols[reloc.Index]->isTypeFunction() && symbols[reloc.Index]->isUndefined() &&
                        symbols[reloc.Index]->Info.Name == unpackerName,
                    name + splitHeapRequired);
        }
    }
    require(references == 1, name + splitHeapRequired);
}

// A function of a member as the engines' limits are reported: its name,
// demangled, and for Julia code the name the code generator derived it from.
std::string describeFunction(const wasm::WasmFunction &function)
{
    StringRef name = !function.SymbolName.empty() ? function.SymbolName : function.DebugName;
    if (name.empty())
        return ("function #" + Twine(function.Index)).str();
    std::string described = demangle(name);
    for (StringRef prefix : {"julia_", "jfptr_", "japi1_", "japi3_", "jlcapi_", "tojlinvoke", "j_", "jlplt_"}) {
        if (name.starts_with(prefix)) {
            StringRef base = name.drop_front(prefix.size()).rtrim("0123456789");
            if (base.ends_with("_"))
                base = base.drop_back();
            if (!base.empty())
                described += (" (Julia `" + base + "`)").str();
            break;
        }
    }
    return described;
}

// Every function type of a member, and every function it defines, must be
// within the limits that WebAssembly engines share; a module that is not fails
// to compile. A type over the limits is reported for each function it declares
// or imports, or once if none uses it (it may still type a block or an indirect
// call). Each violation is reported as found; the image is refused once every
// member is checked.
unsigned engineLimitViolations = 0;

void verifyEngineLimits(const object::WasmObjectFile &object, StringRef name)
{
    auto violation = [&](const Twine &what, const Twine &problem) {
        errs() << "julia-image: " << name << ": " << what << ": " << problem << '\n';
        ++engineLimitViolations;
    };
    ArrayRef<wasm::WasmSignature> types = object.types();
    auto typeProblem = [&](uint32_t index) -> std::string {
        const wasm::WasmSignature &signature = types[index];
        if (signature.Params.size() > JL_WASM_MAX_FUNCTION_PARAMS)
            return (Twine(signature.Params.size()) + " parameters, more than the " +
                    Twine(JL_WASM_MAX_FUNCTION_PARAMS) + " WebAssembly engines accept").str();
        if (signature.Returns.size() > JL_WASM_MAX_FUNCTION_RESULTS)
            return (Twine(signature.Returns.size()) + " results, more than the " +
                    Twine(JL_WASM_MAX_FUNCTION_RESULTS) + " WebAssembly engines accept").str();
        return "";
    };
    SmallVector<bool, 0> typeUsed(types.size(), false);
    for (const wasm::WasmImport &import : object.imports()) {
        if (import.Kind != wasm::WASM_EXTERNAL_FUNCTION && import.Kind != wasm::WASM_EXTERNAL_TAG)
            continue;
        require(import.SigIndex < types.size(), name + ": invalid import type index");
        typeUsed[import.SigIndex] = true;
        std::string problem = typeProblem(import.SigIndex);
        if (!problem.empty())
            violation("import " + import.Module + "." + import.Field, problem);
    }
    for (const wasm::WasmFunction &function : object.functions()) {
        require(function.SigIndex < types.size(), name + ": invalid function type index");
        typeUsed[function.SigIndex] = true;
        std::string problem = typeProblem(function.SigIndex);
        if (!problem.empty())
            violation(describeFunction(function), problem);
        uint64_t locals = types[function.SigIndex].Params.size();
        for (const wasm::WasmLocalDecl &decl : function.Locals)
            locals += decl.Count;
        if (locals > JL_WASM_MAX_FUNCTION_LOCALS)
            violation(describeFunction(function), Twine(locals) + " locals (parameters included), more than the " +
                      Twine(JL_WASM_MAX_FUNCTION_LOCALS) + " WebAssembly engines accept");
        uint64_t body = jl_wasm_function_body_size(function);
        if (body > JL_WASM_MAX_FUNCTION_SIZE)
            violation(describeFunction(function), "a body of " + Twine(body) + " bytes, more than the " +
                      Twine(JL_WASM_MAX_FUNCTION_SIZE) + " WebAssembly engines accept");
    }
    for (const wasm::WasmTag &tag : object.tags()) {
        require(tag.SigIndex < types.size(), name + ": invalid tag type index");
        typeUsed[tag.SigIndex] = true;
    }
    for (uint32_t index = 0; index < types.size(); ++index) {
        std::string problem = typeProblem(index);
        if (!typeUsed[index] && !problem.empty())
            violation("type #" + Twine(index), problem);
    }
}

void requireWithinEngineLimits()
{
    require(engineLimitViolations == 0,
            Twine(engineLimitViolations) + " WebAssembly engine limit violations");
}

struct HeapMember {
    uint64_t size;
    std::string sha256;
    uint64_t alignment;
};

// The heap member defines jl_system_image_data, holding exactly the raw heap at the
// alignment the producer declared, and jl_system_image_size.
void verifyHeapObject(const object::WasmObjectFile &object, ArrayRef<const object::WasmSymbol *> symbols,
                      unsigned width, const HeapMember &heap, StringRef name)
{
    auto blob = definedData(object, symbols, "jl_system_image_data", name);
    auto length = definedData(object, symbols, "jl_system_image_size", name);
    require(length.size() == width / 8, name + ": invalid heap size symbol");
    uint64_t size = width == 64 ? support::endian::read64le(length.data()) : support::endian::read32le(length.data());
    require(blob.size() == heap.size && size == heap.size, name + ": heap size disagrees with manifest");
    require(sha256(toStringRef(blob)) == heap.sha256, name + ": heap bytes do not match manifest");
    const auto *symbol = findSymbol(symbols, "jl_system_image_data");
    const auto &segment = object.dataSegments()[symbol->Info.DataRef.Segment].Data;
    require(symbol->Info.DataRef.Offset == 0 && (uint64_t(1) << segment.Alignment) == heap.alignment,
            name + ": heap is not placed at its declared alignment");
}

enum class MemberRole { Text, Metadata, Sysimg, Heap };

void verifyObject(MemoryBufferRef input, unsigned width, uint64_t fingerprint, StringRef binding, MemberRole role,
                  const HeapMember &heap)
{
    using namespace object;
    StringRef name = input.getBufferIdentifier();
    auto object = check(ObjectFile::createWasmObjectFile(input));
    require(object->isRelocatableObject() && object->getBytesInAddress() * 8 == width,
            name + ": object disagrees with manifest target width");
    require(hasWasmFeature(*object, "exception-handling") && hasWasmFeature(*object, "tail-call"),
            name + ": object is missing required WebAssembly target features");
    unsigned bindings = 0;
    for (const SectionRef &section : object->sections()) {
        const WasmSection &wasmSection = object->getWasmSection(section);
        if (wasmSection.Name == bindingSection) {
            ++bindings;
            require(toStringRef(wasmSection.Content) == binding,
                    name + ": object disagrees with manifest header or member index/count");
        }
    }
    require(bindings == 1, name + ": expected one Julia image member section");
    verifyEngineLimits(*object, name);
    SmallVector<const WasmSymbol *, 8> symbols;
    for (const auto &symbol : object->symbols())
        symbols.push_back(&object->getWasmSymbol(symbol));
    if (role == MemberRole::Sysimg)
        verifySplitHeapReference(*object, symbols, width, name);
    else if (role == MemberRole::Heap)
        verifyHeapObject(*object, symbols, width, heap, name);
    const WasmSymbol *constructor = nullptr;
    unsigned memberInits = 0;
    for (const wasm::WasmInitFunc &init : object->linkingData().InitFunctions) {
        require(init.Symbol < symbols.size(), name + ": invalid init function index");
        const WasmSymbol *symbol = symbols[init.Symbol];
        if (init.Priority == 0 && symbol->isTypeFunction() && symbol->isDefined() &&
                symbol->Info.Name == "jl_verify_image_runtime_layout") {
            require(!constructor, name + ": duplicate runtime-layout constructor");
            constructor = symbol;
        }
        if (init.Priority == 0 && symbol->isTypeFunction() && symbol->isDefined() &&
                symbol->Info.Name == memberInitName)
            ++memberInits;
    }
    require(constructor, name + ": missing runtime-layout constructor");
    require(memberInits == 1, name + ": expected one image member registration constructor");
    auto index = constructor->Info.ElementIndex - object->getNumImportedFunctions();
    require(index < object->functions().size(), name + ": invalid runtime-layout constructor index");
    auto body = object->functions()[index].Body;
    require(body.size() > 1 && body.front() == wasm::WASM_OPCODE_I64_CONST,
            name + ": runtime-layout constructor is missing its fingerprint constant");
    const char *error = nullptr;
    uint64_t constant = decodeSLEB128(body.data() + 1, nullptr, body.end(), &error);
    require(!error && constant == fingerprint, name + ": runtime-layout constructor fingerprint does not match manifest");
}

void verifyManifest(StringRef manifest, StringRef arch = {}, StringRef layoutFile = {})
{
    auto file = check(errorOrToExpected(MemoryBuffer::getFile(manifest)));
    auto parsed = check(json::parse(file->getBuffer()));
    const auto *root = parsed.getAsObject();
    require(root, "expected a manifest object");
    const auto *header = root->get("header");
    const auto *fields = root->getObject("header");
    const auto *members = root->getArray("members");
    require(fields && fields->getInteger("version") == manifestVersion && members && members->size() >= 4,
            "invalid manifest version or member count");
    auto width = fields->getInteger("pointer_width").value_or(0);
    Triple triple(fields->getString("triple").value_or(""));
    require(isWasiP1(triple) && width == (triple.isArch64Bit() ? 64 : 32), "invalid manifest target");
    uint64_t hash = parseFingerprint(fields->getString("runtime_layout_fingerprint").value_or(""),
                                    "invalid manifest runtime-layout fingerprint");
    if (!arch.empty()) {
        require(triple.getArchName() == arch, "manifest target disagrees with link architecture");
        require(hash == readFingerprint(layoutFile), "manifest runtime-layout fingerprint disagrees with target runtime");
    }
    require(fields->getObject("profile") && fields->getString("tool") && fields->getString("llvm"),
            "incomplete manifest header");
    require(isLowerHex(fields->getString("producer_input_sha256").value_or(""), 64),
            "invalid manifest producer input-set digest");

    // text shards, metadata and sysimg from the bitcode archive, then the raw heap
    size_t count = members->size(), bitcode = count - 1;
    const auto *last = (*members)[count - 1].getAsObject();
    require(last, "manifest heap member is incomplete");
    HeapMember heap{uint64_t(last->getInteger("heap_size").value_or(0)),
                    last->getString("heap_sha256").value_or("").str(),
                    uint64_t(last->getInteger("heap_alignment").value_or(0))};
    require(last->getString("kind") == StringRef("raw") && heap.size && isLowerHex(heap.sha256, 64) &&
                heap.alignment && isPowerOf2_64(heap.alignment),
            "manifest heap member is incomplete");
    require(heap.alignment >= JL_WASM_CACHE_BYTE_ALIGNMENT,
            "manifest heap alignment " + Twine(heap.alignment) + " is below the runtime's " +
                Twine(JL_WASM_CACHE_BYTE_ALIGNMENT));
    SmallVector<std::string, 8> names;
    for (const json::Value &entry : *members) {
        size_t index = names.size();
        auto name = (index == bitcode ? std::string(heapStem) : memberStem(index, bitcode)) + ".o";
        const auto *member = entry.getAsObject();
        require(member && member->getString("name") == StringRef(name),
                "manifest members missing or out of order, expected " + Twine(name));
        auto path = outputPath(sys::path::parent_path(manifest), name);
        auto object = check(errorOrToExpected(MemoryBuffer::getFile(path)));
        require(member->getString("sha256") == StringRef(sha256(object->getBuffer())),
                Twine(name) + ": object hash does not match manifest");
        auto role = index == bitcode ? MemberRole::Heap : index == bitcode - 1 ? MemberRole::Sysimg :
                    index == bitcode - 2 ? MemberRole::Metadata : MemberRole::Text;
        verifyObject(object->getMemBufferRef(), width, hash, memberBinding(*header, index, count), role, heap);
        names.push_back(std::move(name));
    }
    requireWithinEngineLimits();
    for (const auto &name : names)
        outs() << name << '\n';
}

void validateTargetFeatures(const TargetMachine &machine, StringRef features)
{
    const auto &subtarget = machine.getMCSubtargetInfo();
    require(subtarget.isCPUStringValid(machine.getTargetCPU()),
            "unknown target CPU: " + machine.getTargetCPU());
    SmallVector<StringRef, 16> flags;
    features.split(flags, ',', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
    for (StringRef flag : flags) {
        require(flag.starts_with('+') || flag.starts_with('-'), "expected signed target feature: " + flag);
        auto available = subtarget.getAllProcessorFeatures();
        auto match = llvm::lower_bound(available, flag.drop_front());
        require(match != available.end() && match->key() == flag.drop_front(), "unknown target feature: " + flag);
    }
}

const Constant *initializer(const Module &M, StringRef name)
{
    auto *global = M.getNamedGlobal(name);
    return global && global->hasInitializer() ? global->getInitializer() : nullptr;
}

// Returns, for the sysimg member of a WASI image, the alignment the heap must be linked at.
uint64_t validateMember(const Module &M, size_t index, size_t count, StringRef name)
{
    auto enabled = [&](StringRef flag) {
        auto *value = mdconst::dyn_extract_or_null<ConstantInt>(M.getModuleFlag(flag));
        return value && value->isOne();
    };
    if (index < count - 2) {
        auto *suffix = dyn_cast_or_null<MDString>(M.getModuleFlag("julia.mv.suffix"));
        require(enabled("julia.mv.enable") && enabled("julia.mv.annotated") &&
                    M.getModuleFlag("julia.mv.specs"), name + ": expected preannotated text shard");
        require(suffix && suffix->getString() == ("_" + Twine(index)).str() &&
                    !M.getModuleFlag("julia.mv.skipcloning"),
                name + ": text shard suffix or clone flags are inconsistent");
        auto *fvars = M.getGlobalVariable("jl_fvars");
        auto *functions = fvars && fvars->hasInitializer() ? fvars->getInitializer() : nullptr;
        auto *table = functions ? dyn_cast<ArrayType>(functions->getType()) : nullptr;
        auto *indices = initializer(M, "jl_fvar_idxs");
        auto *indexType = indices ? dyn_cast<ArrayType>(indices->getType()) : nullptr;
        require(table && fvars->use_empty() && table->getElementType()->isPointerTy() &&
                    indexType && indexType->getElementType()->isIntegerTy(32) &&
                    table->getNumElements() == indexType->getNumElements(),
                name + ": invalid fvar tables");
        if (table->getNumElements()) {
            auto *array = dyn_cast<ConstantArray>(functions);
            require(array && llvm::all_of(array->operands(), [](const Use &operand) {
                return isa<Function>(operand->stripPointerCasts());
            }), name + ": invalid fvar function table");
        }
        return 0;
    }
    require(!M.getModuleFlag("julia.mv.enable"), name + ": unexpected multiversioning in non-text member");
    if (index == count - 2) {
        auto *header = dyn_cast_or_null<ConstantDataArray>(initializer(M, "jl_image_header"));
        require(header && header->getElementType()->isIntegerTy(32) && header->getNumElements() == 4 &&
                    header->getElementAsInteger(0) == 1 && header->getElementAsInteger(1) == count - 2 &&
                    M.getNamedGlobal("jl_image_pointers"),
                name + ": image header disagrees with archive shard count");
    }
    else {
        auto *checksum = dyn_cast_or_null<ConstantInt>(initializer(M, "jl_system_image_checksum"));
        auto *unpack = initializer(M, "jl_image_unpack");
        require(checksum && checksum->getBitWidth() == 32 && unpack, name + ": missing image checksum or unpacker");
        if (isWasiP1(M.getTargetTriple())) {
            auto *unpacker = dyn_cast<Function>(unpack);
            auto *ptr = PointerType::getUnqual(M.getContext());
            auto *type = FunctionType::get(Type::getVoidTy(M.getContext()), {ptr, ptr}, false);
            auto *blob = M.getNamedGlobal("jl_system_image_data");
            auto *length = M.getNamedGlobal("jl_system_image_size");
            require(unpacker && unpacker->getName() == unpackerName && unpacker->isDeclaration() &&
                        unpacker->getFunctionType() == type && blob && blob->isDeclaration() &&
                        blob->getAlign() && length && length->isDeclaration() &&
                        length->getValueType() == M.getDataLayout().getIntPtrType(M.getContext()),
                    name + splitHeapRequired);
            return blob->getAlign()->value();
        }
    }
    return 0;
}

uint32_t heapChecksum(const Module &M, StringRef name)
{
    auto *value = mdconst::dyn_extract_or_null<ConstantInt>(M.getModuleFlag(heapChecksumFlag));
    require(value && value->getBitWidth() == 32, name + ": member is not bound to a heap checksum");
    return value->getZExtValue();
}

// The startup check of a statically linked image: the member registers its index, the
// member count, the checksum of the heap it was produced with and the producer input
// digest with the runtime (jl_register_image_member) before main runs.
void addMemberRegistration(Module &M, size_t index, size_t count, uint32_t checksum,
                           ArrayRef<uint8_t> digest)
{
    auto &C = M.getContext();
    auto *voidTy = Type::getVoidTy(C);
    auto *i32Ty = Type::getInt32Ty(C);
    auto *bytes = ConstantDataArray::get(C, digest);
    auto *digestVar = new GlobalVariable(M, bytes->getType(), true, GlobalValue::PrivateLinkage, bytes,
                                         "jl_image_member_digest");
    auto *init = Function::Create(FunctionType::get(voidTy, false), GlobalValue::InternalLinkage,
                                  memberInitName, M);
    auto profile = getJuliaWasmTargetProfile(M);
    init->addFnAttr("target-cpu", profile.cpu);
    init->addFnAttr("target-features", profile.features);
    auto registerMember = M.getOrInsertFunction("jl_register_image_member", voidTy, i32Ty, i32Ty, i32Ty,
                                                PointerType::getUnqual(C));
    IRBuilder<> builder(BasicBlock::Create(C, "entry", init));
    builder.CreateCall(registerMember, {ConstantInt::get(i32Ty, index), ConstantInt::get(i32Ty, count),
                                        ConstantInt::get(i32Ty, checksum), digestVar});
    builder.CreateRetVoid();
    appendToGlobalCtors(M, init, 0);
}

void checkInputBinding(const Module &M, StringRef name)
{
    if (auto *sections = M.getNamedMetadata("wasm.custom_sections")) {
        for (const auto *section : sections->operands()) {
            auto *sectionName = section->getNumOperands() ? dyn_cast_or_null<MDString>(section->getOperand(0)) : nullptr;
            require(!sectionName || sectionName->getString() != bindingSection,
                    name + ": input already contains a Julia image member section");
        }
    }
}

void configureContext(LLVMContext &context)
{
    context.setDiscardValueNames(true);
    context.setDiagnosticHandlerCallBack([](const DiagnosticInfo *diagnostic, void *) {
        if (diagnostic->getSeverity() != DS_Error)
            return;
        DiagnosticPrinterRawOStream printer(errs());
        errs() << "julia-image: " << currentMember << ": ";
        diagnostic->print(printer);
        errs() << '\n';
        std::exit(1);
    });
}

void addBindingSection(Module &M, StringRef binding)
{
    auto &C = M.getContext();
    auto *sections = M.getOrInsertNamedMetadata("wasm.custom_sections");
    sections->addOperand(MDNode::get(C, {MDString::get(C, bindingSection), MDString::get(C, binding)}));
}

// The heap member: a module with the target, layout record, profile and heap binding of
// the sysimg member it was written with, defining only the heap and its size.
SmallVector<char, 0> emitHeapMember(MemoryBufferRef sysimg, StringRef heap, uint64_t alignment, size_t index,
                                    size_t count, uint32_t checksum, ArrayRef<uint8_t> digest,
                                    StringRef binding, TargetMachine &machine, unsigned optlevel)
{
    LLVMContext context;
    configureContext(context);
    auto source = check(parseBitcodeFile(sysimg, context));
    Module M(heapStem, context);
    M.setTargetTriple(source->getTargetTriple());
    M.setDataLayout(source->getDataLayout());
    auto *flags = M.getOrInsertModuleFlagsMetadata();
    for (auto *flag : source->getModuleFlagsMetadata()->operands())
        flags->addOperand(flag);
    applyJuliaWasmTargetProfile(M, getJuliaWasmTargetProfile(M));
    auto *bytes = ConstantDataArray::getRaw(heap, heap.size(), Type::getInt8Ty(context));
    auto *data = new GlobalVariable(M, bytes->getType(), false, GlobalValue::ExternalLinkage, bytes,
                                    "jl_system_image_data");
    data->setAlignment(Align(alignment));
    auto *intptr = M.getDataLayout().getIntPtrType(context);
    new GlobalVariable(M, intptr, true, GlobalValue::ExternalLinkage, ConstantInt::get(intptr, heap.size()),
                       "jl_system_image_size");
    addBindingSection(M, binding);
    addMemberRegistration(M, index, count, checksum, digest);
    return std::move(check(emitImageMember(M, machine, optlevel, false, true, false)).obj);
}

struct BodyPolicy {
    unsigned alternatives = (1u << JL_WASM_SHRINK_COUNT) - 1;
    uint64_t limit = JL_WASM_MAX_FUNCTION_SIZE;
    StringRef report;
    StringRef omissions;
};

json::Object bodyRecord(StringRef member, const WasmBodyRecord &record, uint64_t limit)
{
    json::Array tried;
    for (const auto &how : record.tried)
        tried.push_back(how);
    json::Object entry{{"member", member}, {"symbol", record.symbol}, {"size", record.size},
                       {"final_size", record.final_size}, {"limit", limit}, {"locals", record.locals},
                       {"tried", std::move(tried)}, {"helpers", record.helpers}};
    if (record.helpers)
        entry["largest_helper"] = record.largest_helper;
    return entry;
}

void logBody(StringRef what, const json::Object &entry)
{
    errs() << "julia-image: oversized body " << what << ": " << json::Value(json::Object(entry)) << '\n';
}

// The approved omissions: the entries of an earlier run's report, which the
// producer was asked to leave without code.
json::Array loadOmissions(StringRef file)
{
    if (file.empty())
        return {};
    auto bytes = check(errorOrToExpected(MemoryBuffer::getFile(file)));
    auto data = check(json::parse(bytes->getBuffer()));
    auto *entries = data.getAsArray();
    require(entries && !entries->empty(), "expected a nonempty image omission report");
    StringSet<> symbols;
    for (const auto &entry : *entries) {
        const auto *fields = entry.getAsObject();
        auto symbol = fields ? fields->getString("symbol") : std::nullopt;
        require(symbol && symbols.insert(*symbol).second, "image omission report: expected distinct symbols");
    }
    return std::move(*entries);
}

// The producer's record of a member's omissions, by symbol: name and signature.
StringMap<std::pair<std::string, std::string>> producerOmissions(const Module &M, StringRef name)
{
    StringMap<std::pair<std::string, std::string>> result;
    auto *flag = dyn_cast_or_null<MDString>(M.getModuleFlag(jl_wasm_image_omissions_flag));
    if (!flag)
        return result;
    SmallVector<StringRef, 4> lines;
    flag->getString().split(lines, '\n', -1, false);
    for (StringRef line : lines) {
        SmallVector<StringRef, 3> fields;
        line.split(fields, '\t', 2);
        require(fields.size() == 3 && result.try_emplace(fields[0], fields[1].str(), fields[2].str()).second,
                name + ": malformed producer omission record");
    }
    return result;
}

void emitArchive(const Triple &triple, StringRef cpu, StringRef features, unsigned optlevel,
                 unsigned debuglevel, StringRef input, StringRef directory,
                 StringRef layoutFile, StringRef heapFile, bool bitcode, bool object, bool assembly,
                 const BodyPolicy &bodyPolicy)
{
    const bool wasm = triple.isWasm();
    const Triple host(sys::getProcessTriple());
    const bool native = triple.getArch() == host.getArch() && triple.getSubArch() == host.getSubArch() &&
        triple.getOS() == host.getOS() && triple.getEnvironment() == host.getEnvironment() &&
        triple.getObjectFormat() == host.getObjectFormat();
    require(wasm ? isWasiP1(triple) : native,
            "expected a same-target native triple or a wasm32/wasm64 WASI preview 1 triple");
    require(wasm == !layoutFile.empty(), wasm ? "WASI emission requires --runtime-layout FILE" :
                                              "--runtime-layout is only supported for WASI emission");
    require(wasm == !heapFile.empty(), wasm ? "WASI emission requires --heap FILE" :
                                            "--heap is only supported for WASI emission");
    require((bodyPolicy.report.empty() && bodyPolicy.omissions.empty()) || (wasm && object),
            "image body reports and omissions require WASI object emission");
    auto omissions = loadOmissions(bodyPolicy.omissions);
    StringMap<std::pair<std::string, std::string>> omitted;
    uint64_t fingerprint = wasm ? readFingerprint(layoutFile) : 0;
    if (wasm) {
        SmallVector<StringRef, 16> flags;
        features.split(flags, ',');
        require(!llvm::is_contained(flags, triple.isArch64Bit() ? "-memory64" : "+memory64"),
                "WebAssembly memory64 feature disagrees with requested target");
        for (StringRef feature : {StringRef("exception-handling"), StringRef("tail-call")}) {
            require(llvm::is_contained(flags, ("+" + feature).str()) &&
                    !llvm::is_contained(flags, ("-" + feature).str()),
                    "WebAssembly profile must enable " + feature);
        }
    }
    InitializeAllTargetInfos();
    InitializeAllTargets();
    InitializeAllTargetMCs();
    InitializeAllAsmPrinters();
    InitializeAllAsmParsers();
    // WebAssembly FastISel selects scalar compares for vector icmp/fcmp operands. Functions
    // that run at -O0 inside an optimized module (optnone) select with FastISel unless the
    // option disables it, so it is off for every WebAssembly function.
    const char *args[] = {"julia-image", "-wasm-enable-sjlj", "-wasm-use-legacy-eh=false",
                          "-fast-isel=false"};
#ifdef _HAS_INT128_
    constexpr unsigned nativeFPConvertBits = 128;
#else
    constexpr unsigned nativeFPConvertBits = 64;
#endif
    jl_init_llvm_codegen_options(debuglevel, wasm ? 128 : nativeFPConvertBits,
                                 ArrayRef(args).take_front(wasm ? 4 : 1), "JULIA_LLVM_ARGS");
    auto machine = check(createAOTTargetMachine(triple, cpu, features, TargetOptions(), optlevel));
    validateTargetFeatures(*machine, features);
    auto dataLayout = jl_create_datalayout(*machine);

    auto source = check(errorOrToExpected(MemoryBuffer::getFile(input)));
    auto archive = check(object::Archive::create(source->getMemBufferRef()));
    require(!archive->isThin(), "expected a self-contained bitcode archive");
    SmallVector<MemoryBufferRef, 8> inputs;
    Error error = Error::success();
    for (const auto &child : archive->children(error))
        inputs.push_back(check(child.getMemoryBufferRef()));
    check(std::move(error));
    require(inputs.size() >= 3, "expected text, metadata and sysimg members");
    for (size_t i = 0; i < inputs.size(); ++i) {
        auto name = unoptimizedName(memberStem(i, inputs.size()));
        require(inputs[i].getBufferIdentifier() == name,
                "archive members missing or out of order, expected " + Twine(name));
    }
    // Validate the entire archive while keeping at most one member materialized.
    SmallVector<uint32_t, 8> checksums;
    uint64_t heapAlignment = 0;
    for (auto [index, buffer] : llvm::enumerate(inputs)) {
        StringRef name = currentMember = buffer.getBufferIdentifier();
        LLVMContext context;
        configureContext(context);
        auto module = check(parseBitcodeFile(buffer, context));
        require(module->getTargetTriple() == triple, name + ": module triple disagrees with requested target");
        require(module->getDataLayout() == dataLayout, name + ": data layout disagrees with requested target");
        require(!verifyModule(*module, &errs()), name + ": invalid LLVM IR");
        if (uint64_t alignment = validateMember(*module, index, inputs.size(), name))
            heapAlignment = alignment;

        if (wasm) {
            require(fingerprint == getJuliaRuntimeLayoutFingerprint(*module),
                    name + ": runtime-layout fingerprint disagrees with target runtime");
            require(module->getModuleFlag("julia.cpu") && module->getModuleFlag("julia.cpu.features"),
                    name + ": expected Julia WebAssembly CPU and feature flags");
            auto profile = getJuliaWasmTargetProfile(*module);
            require(profile.cpu == cpu && profile.features == features,
                    name + ": target profile disagrees with requested CPU or features");
            applyJuliaWasmTargetProfile(*module, profile);
            checkInputBinding(*module, name);
            for (auto &entry : producerOmissions(*module, name))
                require(omitted.try_emplace(entry.getKey(), entry.getValue()).second,
                        name + ": producer omitted " + entry.getKey() + " twice");
            checksums.push_back(heapChecksum(*module, name));
            if (index == inputs.size() - 1) {
                auto *heap = dyn_cast_or_null<ConstantInt>(initializer(*module, "jl_system_image_checksum"));
                require(heap && heap->getZExtValue() == checksums.back(),
                        name + ": heap checksum disagrees with the member binding");
            }
        }
    }
    std::unique_ptr<MemoryBuffer> heap;
    SmallVector<MemoryBufferRef, 8> producerInputs(inputs);
    if (wasm) {
        require(llvm::all_equal(checksums), "archive members were produced with different heaps");
        currentMember = heapFile;
        heap = check(errorOrToExpected(MemoryBuffer::getFile(heapFile, /*IsText=*/false,
                                                             /*RequiresNullTerminator=*/false)));
        auto header = parseHeap(heap->getBuffer(), triple, dataLayout.getPointerSizeInBits());
        require(header.checksum == checksums.back(), "heap: written by another producer run than the code");
        require(heapAlignment >= JL_WASM_CACHE_BYTE_ALIGNMENT,
                "heap: the sysimg member declares no heap alignment the runtime can restore from");
        producerInputs.push_back(MemoryBufferRef(heap->getBuffer(), heapInputName));
    }
    // the bitcode members, and the raw heap for WASI
    const size_t count = producerInputs.size();
    auto digest = inputSetDigest(producerInputs);

    while (directory.size() > 1 && sys::path::is_separator(directory.back()))
        directory = directory.drop_back();
    require(!directory.empty() && !sys::fs::exists(directory), directory + ": output directory must be new");
    SmallString<128> destination(directory);
    check(errorCodeToError(sys::fs::make_absolute(destination)));
    check(errorCodeToError(sys::fs::createUniqueDirectory(Twine(destination) + ".tmp", stagingDirectory)));

    json::Value manifestHeader = nullptr;
    json::Array manifestMembers, sizeRetries, pendingOmissions;
    if (wasm) {
        manifestHeader = json::Object{
            {"version", manifestVersion}, {"triple", triple.str()},
            {"pointer_width", dataLayout.getPointerSizeInBits()},
            {"runtime_layout_fingerprint", formatv("{0:x-16}", fingerprint).str()},
            {"producer_input_sha256", toHex(digest, /*LowerCase=*/true)},
            {"tool", "julia-image " JULIA_VERSION_STRING}, {"llvm", LLVM_VERSION_STRING},
            {"profile", json::Object{
                {"cpu", cpu}, {"features", features}, {"opt_level", optlevel},
                {"debug_level", debuglevel}, {"relocation_model", "static"},
                {"code_model", "small"}, {"exception_handling", "standard"}, {"sjlj", true}}}};
    }
    // Every method the producer left without code is one the emitter asked for.
    require(omitted.size() == omissions.size(), "the producer's omissions disagree with the image omission report");
    for (auto &entry : omissions) {
        auto &fields = *entry.getAsObject();
        auto it = omitted.find(*fields.getString("symbol"));
        require(it != omitted.end(), "the producer did not omit " + *fields.getString("symbol"));
        fields["name"] = it->second.first;
        fields["signature"] = it->second.second;
        fields["action"] = "interpreted";
        logBody("left without code", fields);
    }
    if (!omissions.empty())
        (*manifestHeader.getAsObject())["omitted_methods"] = std::move(omissions);
    for (auto [index, buffer] : llvm::enumerate(inputs)) {
        auto stem = memberStem(index, inputs.size());
        currentMember = buffer.getBufferIdentifier();
        LLVMContext context;
        configureContext(context);
        std::string binding;
        if (wasm)
            binding = memberBinding(manifestHeader, index, count);
        auto module = check(parseBitcodeFile(buffer, context));
        if (wasm) {
            applyJuliaWasmTargetProfile(*module, getJuliaWasmTargetProfile(*module));
            addBindingSection(*module, binding);
            addMemberRegistration(*module, index, count, checksums[index], digest);
        }
        WasmBodyLimit bodies;
        bodies.alternatives = bodyPolicy.alternatives;
        bodies.limit = bodyPolicy.limit;
        auto outputs = check(wasm ? emitImageMember(*module, *machine, optlevel, bitcode, object, assembly, bodies)
                                  : emitImageMember(*module, *machine, optlevel, bitcode, object, assembly));
        bool fits = true;
        for (const auto &record : bodies.records) {
            auto entry = bodyRecord(currentMember, record, bodies.limit);
            if (record.fits(bodies.limit)) {
                logBody("brought within the limit", entry);
                sizeRetries.push_back(std::move(entry));
            }
            else {
                logBody("still over the limit", entry);
                pendingOmissions.push_back(std::move(entry));
                fits = false;
            }
        }
        // The producer is asked to leave the remaining methods without code.
        if (!fits && !bodyPolicy.report.empty())
            continue;
        if (bitcode) {
            auto [role, shard] = StringRef(stem).split('#');
            writeOutput(stagingDirectory, (role + "_opt" + (shard.empty() ? Twine() : "#" + Twine(shard)) + ".bc").str(),
                        StringRef(outputs.opt.data(), outputs.opt.size()));
        }
        if (assembly)
            writeOutput(stagingDirectory, stem + ".s", StringRef(outputs.asm_.data(), outputs.asm_.size()));
        if (object) {
            auto filename = stem + ".o";
            StringRef bytes(outputs.obj.data(), outputs.obj.size());
            if (wasm) {
                auto role = index == inputs.size() - 1 ? MemberRole::Sysimg :
                            index == inputs.size() - 2 ? MemberRole::Metadata : MemberRole::Text;
                verifyObject(MemoryBufferRef(bytes, filename), dataLayout.getPointerSizeInBits(), fingerprint, binding,
                             role, HeapMember{});
                manifestMembers.push_back(json::Object{{"name", filename}, {"sha256", sha256(bytes)}});
            }
            writeOutput(stagingDirectory, filename, bytes);
        }
    }
    if (!pendingOmissions.empty() && !bodyPolicy.report.empty()) {
        std::string contents = formatv("{0:2}\n", json::Value(std::move(pendingOmissions))).str();
        auto report = check(FileOutputBuffer::create(bodyPolicy.report, contents.size()));
        llvm::copy(contents, report->getBufferStart());
        check(report->commit());
        std::exit(3);
    }
    if (wasm && object) {
        size_t index = count - 1;
        StringRef bytes = heap->getBuffer();
        HeapMember member{bytes.size(), sha256(bytes), heapAlignment};
        auto binding = memberBinding(manifestHeader, index, count);
        currentMember = heapFile;
        auto obj = emitHeapMember(inputs.back(), bytes, heapAlignment, index, count, checksums.back(), digest,
                                  binding, *machine, optlevel);
        auto filename = (heapStem + ".o").str();
        StringRef objBytes(obj.data(), obj.size());
        verifyObject(MemoryBufferRef(objBytes, filename), dataLayout.getPointerSizeInBits(), fingerprint, binding,
                     MemberRole::Heap, member);
        currentMember = {};
        requireWithinEngineLimits();
        manifestMembers.push_back(json::Object{{"name", filename}, {"sha256", sha256(objBytes)}, {"kind", "raw"},
                                               {"heap_size", member.size}, {"heap_sha256", member.sha256},
                                               {"heap_alignment", member.alignment}});
        writeOutput(stagingDirectory, filename, objBytes);
        json::Object manifest{{"header", std::move(manifestHeader)}, {"members", std::move(manifestMembers)}};
        if (!sizeRetries.empty())
            manifest["size_retries"] = std::move(sizeRetries);
        writeOutput(stagingDirectory, manifestName, formatv("{0:2}\n", json::Value(std::move(manifest))).str());
    }
    check(errorCodeToError(sys::fs::rename(stagingDirectory, destination)));
    stagingDirectory.clear();
}

} // anonymous namespace

extern "C" JL_DLLEXPORT_CODEGEN int jl_image_main(int argc, char **argv)
{
    std::atexit(removeStagingDirectory);
    ScopedFatalErrorHandler handler([](void *, const char *reason, bool) {
        errs() << "julia-image: ";
        if (!currentMember.empty())
            errs() << currentMember << ": ";
        errs() << reason << '\n';
        std::exit(1);
    });
    if ((argc == 3 || argc == 5) && StringRef(argv[1]) == "verify") {
        verifyManifest(argv[2], argc == 5 ? argv[3] : "", argc == 5 ? argv[4] : "");
        return 0;
    }
    if (argc >= 3 && StringRef(argv[1]) == "limits") {
        for (int i = 2; i < argc; ++i) {
            auto file = check(errorOrToExpected(MemoryBuffer::getFile(argv[i], /*IsText=*/false,
                                                                     /*RequiresNullTerminator=*/false)));
            auto object = check(object::ObjectFile::createWasmObjectFile(file->getMemBufferRef()));
            verifyEngineLimits(*object, argv[i]);
        }
        requireWithinEngineLimits();
        return 0;
    }
    if (argc >= 10 && StringRef(argv[1]) == "emit") {
        StringRef layoutFile, heapFile;
        BodyPolicy bodyPolicy;
        for (;;) {
            StringRef option(argv[2]);
            if (option.consume_front("--oversize-alternatives=")) {
                bodyPolicy.alternatives = 0;
                SmallVector<StringRef, 4> names;
                option.split(names, ',', -1, false);
                for (StringRef name : names) {
                    unsigned how = 0;
                    while (how < JL_WASM_SHRINK_COUNT && name != jl_wasm_shrink_name(how))
                        how++;
                    require(how < JL_WASM_SHRINK_COUNT, "unknown oversize alternative: " + name);
                    bodyPolicy.alternatives |= 1u << how;
                }
                ++argv;
                --argc;
                continue;
            }
            // A lower size to aim for than the engines', to test the alternatives on small functions.
            if (option.consume_front("--oversize-limit=")) {
                require(!option.getAsInteger(10, bodyPolicy.limit) && bodyPolicy.limit > 0 &&
                        bodyPolicy.limit <= JL_WASM_MAX_FUNCTION_SIZE,
                        "--oversize-limit takes a byte count of at most " + Twine(JL_WASM_MAX_FUNCTION_SIZE));
                ++argv;
                --argc;
                continue;
            }
            StringRef *file = StringSwitch<StringRef *>(option)
                .Case("--runtime-layout", &layoutFile).Case("--heap", &heapFile)
                .Case("--oversize-report", &bodyPolicy.report).Case("--oversize-omissions", &bodyPolicy.omissions)
                .Default(nullptr);
            if (!file)
                break;
            require(argc >= 12, "expected " + option + " FILE followed by emission arguments");
            *file = argv[3];
            argv += 2;
            argc -= 2;
        }
        Triple triple(Triple::normalize(argv[2]));
        StringRef cpu(argv[3]), features(argv[4]);
        unsigned optlevel, debuglevel;
        require(!StringRef(argv[5]).getAsInteger(10, optlevel) && optlevel <= 3,
                "optimization level must be 0 through 3");
        require(!StringRef(argv[6]).getAsInteger(10, debuglevel) && debuglevel <= 2,
                "debug level must be 0 through 2");
        bool bitcode = false, object = false, assembly = false;
        for (StringRef kind : ArrayRef(argv + 9, argc - 9)) {
            if (kind == "bitcode")
                bitcode = true;
            else if (kind == "object")
                object = true;
            else if (kind == "assembly")
                assembly = true;
            else
                require(false, "unknown output kind: " + kind);
        }
        emitArchive(triple, cpu, features == "-" ? StringRef() : features, optlevel, debuglevel,
                    argv[7], argv[8], layoutFile, heapFile, bitcode, object, assembly, bodyPolicy);
        return 0;
    }
    errs() << "usage: julia-image emit [--runtime-layout FILE --heap FILE] [--oversize-alternatives=minsize,outline,split]\n"
              "                        [--oversize-limit=BYTES]\n"
              "                        [--oversize-report FILE] [--oversize-omissions FILE] TRIPLE CPU FEATURES OPT DEBUG INPUT.a OUTPUT-DIR "
              "{object|bitcode|assembly}...\n"
              "       julia-image verify OUTPUT-DIR/manifest.json [ARCH RUNTIME-LAYOUT]\n"
              "       julia-image limits WASM-FILE...\n";
    return 2;
}
