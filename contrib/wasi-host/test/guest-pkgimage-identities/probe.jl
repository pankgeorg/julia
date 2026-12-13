# This file is a part of Julia. License is MIT: https://julialang.org/license

include(joinpath(@__DIR__, "../guest-jit-repl/jitstats.jl"))
const mode = only(ARGS)
const noise = [zeros(UInt8, 1024) for _ in 1:(mode == "early" ? 6000 : mode == "late" ? 400 : 0)]
if mode == "early"
    using PCNoise
end
s0 = JITStats.stats()
using PCMid, PCLeaf
if mode != "early"
    using PCNoise
end
for mod in (PCMid, PCLeaf, PCNoise)
    @assert endswith(Base.pkgorigins[Base.PkgId(mod)].cachepath, ".ji")
end
@assert PCMid.INIT_COUNT[] == 1
@assert PCMid.PCLeaf === PCLeaf
mi = Base.specialize_method(Base._which(Tuple{typeof(PCLeaf.sumsq),Int}))
ci = mi.cache
@assert ci.inferred isa String && ci.owner === nothing && ci.invoke == C_NULL
@assert JITStats.stats().requests == s0.requests
@assert PCLeaf.sumsq(1000) == 333833500
GC.gc(true)
@assert PCLeaf.sumsq(3) == 14
@eval PCLeaf sumsq(n::Int) = n + 4
@assert Base.invokelatest(PCLeaf.sumsq, 3) == 7
using PCWitness
@assert PCMid.INIT_COUNT[] == 1
println("initializer count=1 result=333833500 after_gc=14 latest=7")
