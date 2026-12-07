// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "aotcompile.h"
#include "jitlayers.h"
#include "julia_version.h"
#include "llvm-runtime-layout.h"
#include "passes.h"

#include <llvm/ADT/StringExtras.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/MCSubtargetInfo.h>
#include <llvm/Object/Archive.h>
#include <llvm/Object/Wasm.h>
#include <llvm/Support/FileOutputBuffer.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/FormatVariadic.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/LEB128.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Target/TargetMachine.h>

using namespace llvm;

namespace {

constexpr StringLiteral manifestName = "manifest.json";
constexpr StringLiteral bindingSection = "julia.image.member";
ExitOnError check("julia-image: ");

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

std::string objectHash(StringRef contents)
{
    return toHex(SHA256::hash(arrayRefFromStringRef(contents)), /*LowerCase=*/true);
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

void verifyObject(MemoryBufferRef input, unsigned width, uint64_t fingerprint, StringRef binding)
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
                    name + ": object disagrees with manifest fingerprint, profile or member index/count");
        }
    }
    require(bindings == 1, name + ": expected one Julia image member section");
    SmallVector<const WasmSymbol *, 8> symbols;
    for (const auto &symbol : object->symbols())
        symbols.push_back(&object->getWasmSymbol(symbol));
    const WasmSymbol *constructor = nullptr;
    for (const wasm::WasmInitFunc &init : object->linkingData().InitFunctions) {
        require(init.Symbol < symbols.size(), name + ": invalid init function index");
        const WasmSymbol *symbol = symbols[init.Symbol];
        if (init.Priority == 0 && symbol->isTypeFunction() && symbol->isDefined() &&
                symbol->Info.Name == "jl_verify_image_runtime_layout") {
            require(!constructor, name + ": duplicate runtime-layout constructor");
            constructor = symbol;
        }
    }
    require(constructor, name + ": missing runtime-layout constructor");
    auto index = constructor->Info.ElementIndex - object->getNumImportedFunctions();
    require(index < object->functions().size(), name + ": invalid runtime-layout constructor index");
    auto body = object->functions()[index].Body;
    require(body.size() > 1 && body.front() == wasm::WASM_OPCODE_I64_CONST,
            name + ": runtime-layout constructor is missing its fingerprint constant");
    const char *error = nullptr;
    uint64_t constant = decodeSLEB128(body.data() + 1, nullptr, body.end(), &error);
    require(!error && constant == fingerprint, name + ": runtime-layout constructor fingerprint does not match manifest");
}

void verifyManifest(StringRef manifest)
{
    auto file = check(errorOrToExpected(MemoryBuffer::getFile(manifest)));
    auto parsed = check(json::parse(file->getBuffer()));
    const auto *root = parsed.getAsObject();
    require(root, "expected a manifest object");
    const auto *header = root->get("header");
    const auto *fields = root->getObject("header");
    const auto *members = root->getArray("members");
    require(fields && fields->getInteger("version") == 1 && members && members->size() >= 3,
            "invalid manifest version or member count");
    auto width = fields->getInteger("pointer_width").value_or(0);
    Triple triple(fields->getString("triple").value_or(""));
    require(isWasiP1(triple) && width == (triple.isArch64Bit() ? 64 : 32), "invalid manifest target");
    auto fingerprint = fields->getString("runtime_layout_fingerprint").value_or("");
    uint64_t hash;
    require(fingerprint.size() == 16 && !fingerprint.getAsInteger(16, hash),
            "invalid manifest runtime-layout fingerprint");
    require(fields->getObject("profile") && fields->getString("tool") && fields->getString("llvm"),
            "incomplete manifest header");

    SmallVector<std::string, 8> names;
    for (const json::Value &entry : *members) {
        size_t index = names.size();
        auto name = memberStem(index, members->size()) + ".o";
        const auto *member = entry.getAsObject();
        require(member && member->getString("name") == StringRef(name),
                "manifest members missing or out of order, expected " + Twine(name));
        auto path = outputPath(sys::path::parent_path(manifest), name);
        auto object = check(errorOrToExpected(MemoryBuffer::getFile(path)));
        require(member->getString("sha256") == StringRef(objectHash(object->getBuffer())),
                Twine(name) + ": object hash does not match manifest");
        verifyObject(object->getMemBufferRef(), width, hash, memberBinding(*header, index, members->size()));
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
                    M.getNamedGlobal("jl_fvars") && M.getNamedGlobal("jl_fvar_idxs"),
                name + ": text shard suffix or fvar tables are missing or inconsistent");
        return;
    }
    require(!M.getModuleFlag("julia.mv.enable"), name + ": unexpected multiversioning in non-text member");
    if (index == count - 2) {
        auto *global = M.getNamedGlobal("jl_image_header");
        auto *header = global && global->hasInitializer() ? dyn_cast<ConstantDataArray>(global->getInitializer()) : nullptr;
        require(header && header->getElementType()->isIntegerTy(32) && header->getNumElements() == 4 &&
                    header->getElementAsInteger(0) == 1 && header->getElementAsInteger(1) == count - 2 &&
                    M.getNamedGlobal("jl_image_pointers"),
                name + ": image header disagrees with archive shard count");
    }
    else {
        require(M.getNamedGlobal("jl_system_image_checksum") && M.getNamedGlobal("jl_image_unpack"),
                name + ": missing image checksum or unpacker");
    }
}

void emitArchive(const Triple &triple, StringRef cpu, StringRef features, unsigned optlevel,
                 unsigned debuglevel, StringRef input, StringRef directory,
                 bool bitcode, bool object, bool assembly)
{
    const bool wasm = triple.isWasm();
    const Triple host(sys::getProcessTriple());
    const bool native = triple.getArch() == host.getArch() && triple.getSubArch() == host.getSubArch() &&
        triple.getOS() == host.getOS() && triple.getEnvironment() == host.getEnvironment() &&
        triple.getObjectFormat() == host.getObjectFormat();
    require(wasm ? isWasiP1(triple) : native,
            "expected a same-target native triple or a wasm32/wasm64 WASI preview 1 triple");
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
    check(errorCodeToError(sys::fs::create_directory(directory, /*IgnoreExisting=*/false)));

    json::Value manifestHeader = nullptr;
    json::Array manifestMembers;
    std::optional<uint64_t> fingerprint;
    for (auto [index, buffer] : llvm::enumerate(inputs)) {
        auto stem = memberStem(index, inputs.size());
        StringRef name = buffer.getBufferIdentifier();
        LLVMContext context;
        context.setDiscardValueNames(true);
        auto module = check(parseBitcodeFile(buffer, context));
        require(module->getTargetTriple() == triple, name + ": module triple disagrees with requested target");
        require(module->getDataLayout() == dataLayout, name + ": data layout disagrees with requested target");
        require(!verifyModule(*module, &errs()), name + ": invalid LLVM IR");
        validateMember(*module, index, inputs.size(), name);

        std::string binding;
        if (wasm) {
            uint64_t hash = getJuliaRuntimeLayoutFingerprint(*module);
            require(!fingerprint || *fingerprint == hash, name + ": runtime-layout fingerprints differ across members");
            auto profile = getJuliaWasmTargetProfile(*module);
            require(profile.cpu == cpu && profile.features == features,
                    name + ": target profile disagrees with requested CPU or features");
            applyJuliaWasmTargetProfile(*module, profile);
            if (!fingerprint) {
                fingerprint = hash;
                manifestHeader = json::Object{
                    {"version", 1}, {"triple", triple.str()},
                    {"pointer_width", dataLayout.getPointerSizeInBits()},
                    {"runtime_layout_fingerprint", formatv("{0:x-16}", hash).str()},
                    {"tool", "julia-image " JULIA_VERSION_STRING}, {"llvm", LLVM_VERSION_STRING},
                    {"profile", json::Object{
                        {"cpu", cpu}, {"features", features}, {"opt_level", optlevel},
                        {"debug_level", debuglevel}, {"relocation_model", "static"},
                        {"code_model", "small"}, {"exception_handling", "standard"}, {"sjlj", true}}}};
            }
            binding = memberBinding(manifestHeader, index, inputs.size());
            auto *sections = module->getOrInsertNamedMetadata("wasm.custom_sections");
            for (const auto *section : sections->operands()) {
                auto *sectionName = section->getNumOperands() ? dyn_cast_or_null<MDString>(section->getOperand(0)) : nullptr;
                require(!sectionName || sectionName->getString() != bindingSection,
                        name + ": input already contains a Julia image member section");
            }
            sections->addOperand(MDNode::get(context, {MDString::get(context, bindingSection), MDString::get(context, binding)}));
        }

        auto outputs = emitImageMember(*module, *machine, optlevel, bitcode, object, assembly);
        if (bitcode) {
            auto [role, shard] = StringRef(stem).split('#');
            writeOutput(directory, (role + "_opt" + (shard.empty() ? Twine() : "#" + Twine(shard)) + ".bc").str(),
                        StringRef(outputs.opt.data(), outputs.opt.size()));
        }
        if (assembly)
            writeOutput(directory, stem + ".s", StringRef(outputs.asm_.data(), outputs.asm_.size()));
        if (object) {
            auto filename = stem + ".o";
            StringRef bytes(outputs.obj.data(), outputs.obj.size());
            if (wasm) {
                verifyObject(MemoryBufferRef(bytes, filename), dataLayout.getPointerSizeInBits(), *fingerprint, binding);
                manifestMembers.push_back(json::Object{{"name", filename}, {"sha256", objectHash(bytes)}});
            }
            writeOutput(directory, filename, bytes);
        }
    }
    if (wasm && object) {
        json::Value manifest = json::Object{{"header", std::move(manifestHeader)}, {"members", std::move(manifestMembers)}};
        writeOutput(directory, manifestName, formatv("{0:2}\n", manifest).str());
    }
}

} // anonymous namespace

extern "C" JL_DLLEXPORT_CODEGEN int jl_image_main(int argc, char **argv)
{
    if (argc == 3 && StringRef(argv[1]) == "verify") {
        verifyManifest(argv[2]);
        return 0;
    }
    if (argc >= 10 && StringRef(argv[1]) == "emit") {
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
                    argv[7], argv[8], bitcode, object, assembly);
        return 0;
    }
    errs() << "usage: julia-image emit TRIPLE CPU FEATURES OPT DEBUG INPUT.a OUTPUT-DIR "
              "{object|bitcode|assembly}...\n"
              "       julia-image verify OUTPUT-DIR/manifest.json\n";
    return 2;
}
