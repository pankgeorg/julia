// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "aotcompile.h"
#include "jitlayers.h"
#include "julia_version.h"
#include "llvm-runtime-layout.h"
#include "passes.h"
#include "wasm-limits.h"

#include <array>
#include <cstdlib>
#include <llvm/ADT/StringExtras.h>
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
constexpr StringLiteral unpackerName = "jl_image_unpack_uncomp";
constexpr StringLiteral embeddedHeapRequired = ": WASI requires an embedded, uncompressed heap (jl_image_unpack_uncomp)";
constexpr int manifestVersion = 2;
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

void verifyEmbeddedHeap(const object::WasmObjectFile &object,
                        ArrayRef<const object::WasmSymbol *> symbols, unsigned width, StringRef name)
{
    auto data = [&](StringRef symbolName) -> wasm::WasmDataReference {
        auto it = llvm::find_if(symbols, [&](const auto *symbol) { return symbol->Info.Name == symbolName; });
        require(it != symbols.end() && (*it)->isTypeData() && (*it)->isDefined(), name + embeddedHeapRequired);
        auto ref = (*it)->Info.DataRef;
        require(ref.Segment < object.dataSegments().size(), name + ": invalid image data segment");
        auto bytes = object.dataSegments()[ref.Segment].Data.Content.size();
        require(ref.Offset <= bytes && ref.Size <= bytes - ref.Offset, name + ": invalid image data symbol bounds");
        return ref;
    };
    auto blob = data("jl_system_image_data");
    auto length = data("jl_system_image_size");
    auto unpack = data("jl_image_unpack");
    require(blob.Size && length.Size == width / 8 && unpack.Size == width / 8 &&
                data("jl_system_image_checksum").Size == 4,
            name + ": invalid embedded heap, length, checksum or unpacker size");
    const uint8_t *size = object.dataSegments()[length.Segment].Data.Content.data() + length.Offset;
    require(blob.Size == (width == 64 ? support::endian::read64le(size) : support::endian::read32le(size)),
            name + ": embedded heap size disagrees with data symbol");

    uint64_t offset = object.dataSegments()[unpack.Segment].SectionOffset + unpack.Offset;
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
                    name + embeddedHeapRequired);
        }
    }
    require(references == 1, name + embeddedHeapRequired);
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

// Every function a member defines must be within the per-function limits that
// WebAssembly engines share; a module holding one that is not fails to compile.
void verifyEngineLimits(const object::WasmObjectFile &object, StringRef name)
{
    unsigned violations = 0;
    auto violation = [&](const wasm::WasmFunction &function, const Twine &what) {
        errs() << "julia-image: " << name << ": " << describeFunction(function) << ": " << what << '\n';
        ++violations;
    };
    for (const wasm::WasmFunction &function : object.functions()) {
        require(function.SigIndex < object.types().size(), name + ": invalid function type index");
        const wasm::WasmSignature &signature = object.types()[function.SigIndex];
        uint64_t params = signature.Params.size(), results = signature.Returns.size();
        uint64_t locals = params;
        for (const wasm::WasmLocalDecl &decl : function.Locals)
            locals += decl.Count;
        if (params > JL_WASM_MAX_FUNCTION_PARAMS)
            violation(function, Twine(params) + " parameters, more than the " + Twine(JL_WASM_MAX_FUNCTION_PARAMS) +
                      " WebAssembly engines accept");
        if (results > JL_WASM_MAX_FUNCTION_RESULTS)
            violation(function, Twine(results) + " results, more than the " + Twine(JL_WASM_MAX_FUNCTION_RESULTS) +
                      " WebAssembly engines accept");
        if (locals > JL_WASM_MAX_FUNCTION_LOCALS)
            violation(function, Twine(locals) + " locals (parameters included), more than the " +
                      Twine(JL_WASM_MAX_FUNCTION_LOCALS) + " WebAssembly engines accept");
        if (function.Size > JL_WASM_MAX_FUNCTION_SIZE)
            violation(function, "a body of " + Twine(function.Size) + " bytes, more than the " +
                      Twine(JL_WASM_MAX_FUNCTION_SIZE) + " WebAssembly engines accept");
    }
    require(violations == 0, name + ": " + Twine(violations) + " WebAssembly engine limit violations");
}

void verifyObject(MemoryBufferRef input, unsigned width, uint64_t fingerprint, StringRef binding, bool sysimg)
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
    if (sysimg)
        verifyEmbeddedHeap(*object, symbols, width, name);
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
    require(fields && fields->getInteger("version") == manifestVersion && members && members->size() >= 3,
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

    SmallVector<std::string, 8> names;
    for (const json::Value &entry : *members) {
        size_t index = names.size();
        auto name = memberStem(index, members->size()) + ".o";
        const auto *member = entry.getAsObject();
        require(member && member->getString("name") == StringRef(name),
                "manifest members missing or out of order, expected " + Twine(name));
        auto path = outputPath(sys::path::parent_path(manifest), name);
        auto object = check(errorOrToExpected(MemoryBuffer::getFile(path)));
        require(member->getString("sha256") == StringRef(sha256(object->getBuffer())),
                Twine(name) + ": object hash does not match manifest");
        verifyObject(object->getMemBufferRef(), width, hash, memberBinding(*header, index, members->size()),
                     index == members->size() - 1);
        names.push_back(std::move(name));
    }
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

void validateMember(const Module &M, size_t index, size_t count, StringRef name)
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
        return;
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
            auto *blob = initializer(M, "jl_system_image_data");
            auto *array = blob ? dyn_cast<ArrayType>(blob->getType()) : nullptr;
            auto *length = dyn_cast_or_null<ConstantInt>(initializer(M, "jl_system_image_size"));
            require(unpacker && unpacker->getName() == unpackerName && unpacker->isDeclaration() &&
                        unpacker->getFunctionType() == type && array && array->getElementType()->isIntegerTy(8) &&
                        array->getNumElements() && length &&
                        length->getType() == M.getDataLayout().getIntPtrType(M.getContext()),
                    name + embeddedHeapRequired);
            require(length->getZExtValue() == array->getNumElements(),
                    name + ": embedded heap size disagrees with data array");
        }
    }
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

void emitArchive(const Triple &triple, StringRef cpu, StringRef features, unsigned optlevel,
                 unsigned debuglevel, StringRef input, StringRef directory,
                 StringRef layoutFile, bool bitcode, bool object, bool assembly)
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
    const char *args[] = {"julia-image", "-wasm-enable-sjlj", "-wasm-use-legacy-eh=false"};
#ifdef _HAS_INT128_
    constexpr unsigned nativeFPConvertBits = 128;
#else
    constexpr unsigned nativeFPConvertBits = 64;
#endif
    jl_init_llvm_codegen_options(debuglevel, wasm ? 128 : nativeFPConvertBits,
                                 ArrayRef(args).take_front(wasm ? 3 : 1), nullptr);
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
    for (auto [index, buffer] : llvm::enumerate(inputs)) {
        StringRef name = currentMember = buffer.getBufferIdentifier();
        LLVMContext context;
        configureContext(context);
        auto module = check(parseBitcodeFile(buffer, context));
        require(module->getTargetTriple() == triple, name + ": module triple disagrees with requested target");
        require(module->getDataLayout() == dataLayout, name + ": data layout disagrees with requested target");
        require(!verifyModule(*module, &errs()), name + ": invalid LLVM IR");
        validateMember(*module, index, inputs.size(), name);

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
            checksums.push_back(heapChecksum(*module, name));
            if (index == inputs.size() - 1) {
                auto *heap = dyn_cast_or_null<ConstantInt>(initializer(*module, "jl_system_image_checksum"));
                require(heap && heap->getZExtValue() == checksums.back(),
                        name + ": heap checksum disagrees with the member binding");
            }
        }
    }
    if (wasm) {
        require(llvm::all_equal(checksums), "archive members were produced with different heaps");
    }
    auto digest = inputSetDigest(inputs);

    while (directory.size() > 1 && sys::path::is_separator(directory.back()))
        directory = directory.drop_back();
    require(!directory.empty() && !sys::fs::exists(directory), directory + ": output directory must be new");
    SmallString<128> destination(directory);
    check(errorCodeToError(sys::fs::make_absolute(destination)));
    check(errorCodeToError(sys::fs::createUniqueDirectory(Twine(destination) + ".tmp", stagingDirectory)));

    json::Value manifestHeader = nullptr;
    json::Array manifestMembers;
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
    for (auto [index, buffer] : llvm::enumerate(inputs)) {
        auto stem = memberStem(index, inputs.size());
        currentMember = buffer.getBufferIdentifier();
        LLVMContext context;
        configureContext(context);
        auto module = check(parseBitcodeFile(buffer, context));
        std::string binding;
        if (wasm) {
            applyJuliaWasmTargetProfile(*module, getJuliaWasmTargetProfile(*module));
            binding = memberBinding(manifestHeader, index, inputs.size());
            auto *sections = module->getOrInsertNamedMetadata("wasm.custom_sections");
            sections->addOperand(MDNode::get(context, {MDString::get(context, bindingSection), MDString::get(context, binding)}));
            addMemberRegistration(*module, index, inputs.size(), checksums[index], digest);
        }

        auto outputs = check(emitImageMember(*module, *machine, optlevel, bitcode, object, assembly));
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
                verifyObject(MemoryBufferRef(bytes, filename), dataLayout.getPointerSizeInBits(), fingerprint, binding,
                             index == inputs.size() - 1);
                manifestMembers.push_back(json::Object{{"name", filename}, {"sha256", sha256(bytes)}});
            }
            writeOutput(stagingDirectory, filename, bytes);
        }
    }
    if (wasm && object) {
        json::Value manifest = json::Object{{"header", std::move(manifestHeader)}, {"members", std::move(manifestMembers)}};
        writeOutput(stagingDirectory, manifestName, formatv("{0:2}\n", manifest).str());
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
    if (argc >= 10 && StringRef(argv[1]) == "emit") {
        StringRef layoutFile;
        if (StringRef(argv[2]) == "--runtime-layout") {
            require(argc >= 12, "expected --runtime-layout FILE followed by emission arguments");
            layoutFile = argv[3];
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
                    argv[7], argv[8], layoutFile, bitcode, object, assembly);
        return 0;
    }
    errs() << "usage: julia-image emit [--runtime-layout FILE] TRIPLE CPU FEATURES OPT DEBUG INPUT.a OUTPUT-DIR "
              "{object|bitcode|assembly}...\n"
              "       julia-image verify OUTPUT-DIR/manifest.json [ARCH RUNTIME-LAYOUT]\n";
    return 2;
}
