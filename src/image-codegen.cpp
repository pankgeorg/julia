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
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Object/Archive.h>
#include <llvm/Object/Wasm.h>
#include <llvm/Support/FileOutputBuffer.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/FormatVariadic.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/Support/JSON.h>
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
    return formatv("{0}:{1}:{2}", index, count, header).str();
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

void verifyObject(MemoryBufferRef input, unsigned width, StringRef binding)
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
    SmallVector<bool, 8> checks;
    for (const auto &symbol : object->symbols()) {
        const auto &info = object->getWasmSymbol(symbol);
        checks.push_back(info.isTypeFunction() && info.isDefined() &&
                         info.Info.Name == "jl_verify_image_runtime_layout");
    }
    require(llvm::any_of(object->linkingData().InitFunctions, [&](const wasm::WasmInitFunc &init) {
        return init.Priority == 0 && init.Symbol < checks.size() && checks[init.Symbol];
    }), name + ": missing runtime-layout constructor");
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
    require(fingerprint.size() == 16 && llvm::all_of(fingerprint, isHexDigit),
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
        verifyObject(object->getMemBufferRef(), width, memberBinding(*header, index, members->size()));
        names.push_back(std::move(name));
    }
    for (const auto &name : names)
        outs() << name << '\n';
}

std::unique_ptr<TargetMachine> createImageMachine(const Triple &triple, StringRef cpu,
                                                  StringRef features, unsigned optlevel)
{
    std::string error;
    const Target *target = TargetRegistry::lookupTarget(triple, error);
    require(target, error);
    std::unique_ptr<MCSubtargetInfo> subtarget(target->createMCSubtargetInfo(triple, cpu, features));
    require(subtarget && subtarget->isCPUStringValid(cpu), "unknown target CPU: " + cpu);
    auto machine = std::unique_ptr<TargetMachine>(target->createTargetMachine(
        triple, cpu, features, TargetOptions(),
        triple.isOSBinFormatELF() ? std::optional(Reloc::PIC_) : std::nullopt,
        CodeModel::Small, CodeGenOptLevelFor(optlevel)));
    require(machine != nullptr, "cannot construct target machine");
    return machine;
}

void emitArchive(const Triple &triple, StringRef cpu, StringRef features, unsigned optlevel,
                 unsigned debuglevel, StringRef input, StringRef directory,
                 bool bitcode, bool object, bool assembly)
{
    const bool wasm = triple.isWasm();
    require(wasm ? isWasiP1(triple) : triple == Triple(sys::getProcessTriple()),
            "expected a same-target native triple or a wasm32/wasm64 WASI preview 1 triple");
    if (wasm) {
        SmallVector<StringRef, 16> flags;
        features.split(flags, ',');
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
    auto machine = createImageMachine(triple, cpu, features, optlevel);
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
        if (index < inputs.size() - 2) {
            require(module->getModuleFlag("julia.mv.annotated") && module->getModuleFlag("julia.mv.specs"),
                    name + ": expected preannotated text shard");
        }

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
                verifyObject(MemoryBufferRef(bytes, filename), dataLayout.getPointerSizeInBits(), binding);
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
