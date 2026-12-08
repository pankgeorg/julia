// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "llvm-version.h"
#include "llvm-codegen-shared.h"
#include <llvm/Support/ErrorHandling.h>
#include <llvm/TargetParser/Host.h>

using namespace llvm;

static std::string gcTransition(bool withRecord)
{
    LLVMContext C;
    Module M("gc-transition", C);
    M.setTargetTriple(Triple(sys::getProcessTriple()));
    M.setDataLayout(sizeof(void*) == 8 ? "e-p:64:64" : "e-p:32:32");
    if (withRecord)
        addJuliaRuntimeLayout(M);

    auto *function = Function::Create(FunctionType::get(Type::getInt8Ty(C),
        {PointerType::getUnqual(C)}, false), GlobalValue::ExternalLinkage, "gc_transition", M);
    IRBuilder<> builder(BasicBlock::Create(C, "entry", function));
    auto *oldState = emit_gc_safe_enter(builder, M.getDataLayout().getIntPtrType(C),
                                       function->getArg(0), true);
    builder.CreateRet(oldState);

    if (cast<LoadInst>(oldState)->getAlign() != Align(1))
        report_fatal_error("GC-state load lost the native alignment");
    for (const auto &instruction : function->getEntryBlock()) {
        if (auto *store = dyn_cast<StoreInst>(&instruction)) {
            if (store->getAlign() != Align(sizeof(void*)))
                report_fatal_error("GC-state store lost the native alignment");
        }
    }

    if (withRecord)
        M.eraseNamedMetadata(M.getModuleFlagsMetadata());
    std::string ir;
    raw_string_ostream out(ir);
    M.print(out, nullptr);
    return ir;
}

int main()
{
    auto fallback = gcTransition(false);
    if (fallback != gcTransition(true))
        report_fatal_error("native runtime layout record changed GC transition IR");
    outs() << fallback;
}
