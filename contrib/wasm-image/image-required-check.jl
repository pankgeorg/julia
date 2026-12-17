# This file is a part of Julia. License is MIT: https://julialang.org/license

@assert ccall(:jl_get_LLVM_VERSION, UInt32, ()) == 0 "expected a compiler-free runtime"
@assert Base.Compiler.ci_from_image(target.cache) "missing specialization"
@assert target.cache.min_world <= world() <= target.cache.max_world "wrong image world"
@assert F.late(Int32(40), nothing) == 41 "late call"
ccall(:jl_gc_collect, Cvoid, (Cint,), 1)
@assert direct.specptr == saved.specptr == C_NULL "stale specptr"
@assert direct.invoke == saved.invoke "stale invoke"
let
    refused = try
        direct(Int32(40))
        false
    catch e
        e isa ErrorException && e.msg === "`llvmcall` requires the compiler"
    end
    @assert refused "expected an interpreted opaque body"
end
@assert saved(Int32(41)) == 42 "saved closure"
@assert Base.Compiler.ci_from_image(caller.cache) "missing compiled caller"
@assert F.apply(saved, Int32(41)) == 42 "compiled caller"
Core.println("saved closure and compiled caller passed")
@assert wrapped[2].invoke == nested[2][2].invoke == saved.invoke "stale nested invoke"
@assert wrapped[2].specptr == nested[2][2].specptr == C_NULL "stale nested specptr"
@assert nested[2][2](Int32(42)) == 43 "nested closure"
@assert Core.invoke(F.plain, explicit_ci, Int32(40)) == 42 "reloaded explicit invoke"
@assert F.plain(Int32(40)) == 42 "interpreted call"
Core.println("compiler-free reload: late 41, saved closure 42, plain 42")
