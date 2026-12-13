// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_WASM_BFLOAT_H
#define JL_WASM_BFLOAT_H

#include <llvm/ADT/DenseMap.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PassManager.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>

// WebAssembly promotes scalar bfloat arguments and results to f32, but
// cannot select the conversions. Keep the bits intact across Julia calls,
// including indirect calls and declarations in other image shards.
struct WasmBFloatABIPass : llvm::PassInfoMixin<WasmBFloatABIPass> {
    static llvm::FunctionType *lower(llvm::FunctionType *ft)
    {
        using namespace llvm;
        auto bits = [](Type *ty) -> Type * {
            return ty->isBFloatTy() ? Type::getInt16Ty(ty->getContext()) : ty;
        };
        if (!ft->getReturnType()->isBFloatTy() && !any_of(ft->params(), [](Type *ty) { return ty->isBFloatTy(); }))
            return nullptr;
        SmallVector<Type *, 8> params;
        for (Type *ty : ft->params())
            params.push_back(bits(ty));
        return FunctionType::get(bits(ft->getReturnType()), params, ft->isVarArg());
    }

    // A bfloat live across a block boundary also gets promoted to f32.
    // Reinterpret the bits in the consuming block, keeping stores integral.
    static void replace(llvm::Value &value, llvm::Value *bits, llvm::Type *ty)
    {
        using namespace llvm;
        SmallVector<Use *, 8> uses;
        for (Use &u : value.uses())
            uses.push_back(&u);
        for (Use *u : uses) {
            Instruction *user = cast<Instruction>(u->getUser());
            if (isa<StoreInst, PHINode, SelectInst>(user)) {
                u->set(bits);
                continue;
            }
            if (isa<BitCastInst>(user) && user->getType() == bits->getType()) {
                user->replaceAllUsesWith(bits);
                user->eraseFromParent();
                continue;
            }
            IRBuilder<> b(user);
            u->set(b.CreateBitCast(bits, ty));
        }
    }

    static void rewrite(llvm::Function &f, llvm::FunctionType *ft)
    {
        using namespace llvm;
        Function *g = Function::Create(ft, f.getLinkage(), f.getAddressSpace(), "", f.getParent());
        g->copyAttributesFrom(&f);
        g->copyMetadata(&f, 0);
        g->takeName(&f);
        g->splice(g->end(), &f);
        if (!g->empty()) {
            for (Argument &a : f.args()) {
                Argument *arg = g->getArg(a.getArgNo());
                arg->takeName(&a);
                if (a.getType()->isBFloatTy())
                    replace(a, arg, a.getType());
                else
                    a.replaceAllUsesWith(arg);
            }
            if (f.getReturnType()->isBFloatTy()) {
                for (BasicBlock &bb : *g) {
                    if (auto *ret = dyn_cast<ReturnInst>(bb.getTerminator())) {
                        IRBuilder<> b(ret);
                        ret->setOperand(0, b.CreateBitCast(ret->getReturnValue(), ft->getReturnType()));
                    }
                }
            }
        }
        f.replaceAllUsesWith(g);
        f.eraseFromParent();
    }

    static void rewrite(llvm::CallBase &call, llvm::FunctionType *ft)
    {
        using namespace llvm;
        IRBuilder<> b(&call);
        for (unsigned i = 0; i < ft->getNumParams(); ++i) {
            Value *arg = call.getArgOperand(i);
            if (arg->getType()->isBFloatTy())
                call.setArgOperand(i, b.CreateBitCast(arg, ft->getParamType(i)));
        }
        Type *result = call.getType();
        call.mutateFunctionType(ft);
        // A musttail result goes straight to the matching Swift return, also lowered to i16.
        if (call.isMustTailCall())
            return;
        if (result->isBFloatTy() && !call.use_empty())
            replace(call, &call, result);
    }

    static void rewriteJoins(llvm::ArrayRef<llvm::Instruction *> joins)
    {
        using namespace llvm;
        Type *i16 = Type::getInt16Ty(joins.front()->getContext());
        DenseMap<Value *, Value *> bits;
        // Other inputs (e.g. loads) must cross block boundaries as bits too.
        auto asBits = [&](Value *v) -> Value * {
            if (Value *cached = bits.lookup(v))
                return cached;
            IRBuilder<> b(v->getContext());
            if (auto *arg = dyn_cast<Argument>(v))
                b.SetInsertPointPastAllocas(arg->getParent());
            else if (auto *invoke = dyn_cast<InvokeInst>(v))
                b.SetInsertPoint(SplitEdge(invoke->getParent(), invoke->getNormalDest())->getTerminator());
            else if (auto *inst = dyn_cast<Instruction>(v))
                b.SetInsertPoint(*inst->getInsertionPointAfterDef());
            return bits[v] = b.CreateBitCast(v, i16);
        };
        for (Instruction *join : joins) {
            for (Use &u : join->operands()) {
                if (u->getType()->isBFloatTy() && !isa<PHINode, SelectInst>(u.get()))
                    u.set(asBits(u.get()));
            }
        }

        // A loop can feed a select back into its own PHI. Create all the
        // integer results before connecting any of their operands.
        for (Instruction *join : joins) {
            Instruction *result;
            if (auto *phi = dyn_cast<PHINode>(join))
                result = PHINode::Create(i16, phi->getNumIncomingValues(), "", phi->getIterator());
            else {
                Value *poison = PoisonValue::get(i16);
                result = SelectInst::Create(join->getOperand(0), poison, poison, "", join->getIterator(), join);
            }
            result->takeName(join);
            result->setDebugLoc(join->getDebugLoc());
            bits[join] = result;
            replace(*join, result, join->getType());
        }

        for (Instruction *join : joins) {
            if (auto *phi = dyn_cast<PHINode>(join)) {
                auto *result = cast<PHINode>(bits.lookup(join));
                for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i)
                    result->addIncoming(phi->getIncomingValue(i), phi->getIncomingBlock(i));
            }
            else {
                auto *result = cast<SelectInst>(bits.lookup(join));
                result->setTrueValue(join->getOperand(1));
                result->setFalseValue(join->getOperand(2));
            }
            join->eraseFromParent();
        }
    }

    llvm::PreservedAnalyses run(llvm::Module &m, llvm::ModuleAnalysisManager &)
    {
        using namespace llvm;
        SmallVector<std::pair<CallBase *, FunctionType *>, 8> calls;
        SmallVector<std::pair<Function *, FunctionType *>, 8> funcs;
        SmallVector<Instruction *, 8> joins;
        for (Function &f : m) {
            if (f.getCallingConv() == CallingConv::Swift)
                if (auto *ft = lower(f.getFunctionType()))
                    funcs.emplace_back(&f, ft);
            for (BasicBlock &bb : f) {
                for (Instruction &i : bb) {
                    if (i.getType()->isBFloatTy() && isa<PHINode, SelectInst>(i))
                        joins.push_back(&i);
                    auto *call = dyn_cast<CallBase>(&i);
                    if (call && call->getCallingConv() == CallingConv::Swift)
                        if (auto *ft = lower(call->getFunctionType()))
                            calls.emplace_back(call, ft);
                }
            }
        }
        for (auto [call, ft] : calls)
            rewrite(*call, ft);
        for (auto [f, ft] : funcs)
            rewrite(*f, ft);
        if (!joins.empty())
            rewriteJoins(joins);
        bool changed = !calls.empty() || !funcs.empty() || !joins.empty();
        return changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
    }

    static bool isRequired() { return true; }
};

#endif
