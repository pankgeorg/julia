# This file is a part of Julia. License is MIT: https://julialang.org/license

include("jitstats.jl")

module WebJITTarget
f(x::Int) = x + 1
end

println("JIT ready")
readline()

before = JITStats.stats()
value = WebJITTarget.f(1)
how = JITStats.how(WebJITTarget.f, (Int,))
after_first = JITStats.stats()
println("JIT first ", value, " ", how)
@assert value == 2

if only(ARGS) == "compiled"
    @assert how == :compiled
    @assert after_first.force == before.force + 1
    @assert after_first.promoted_calls > before.promoted_calls

    @eval WebJITTarget f(x::Int) = x + 2
    value = WebJITTarget.f(1)
    how = JITStats.how(WebJITTarget.f, (Int,))
    after_redefine = JITStats.stats()
    println("JIT redefined ", value, " ", how)
    @assert value == 3 && how == :compiled
    @assert after_redefine.force == after_first.force + 1
    @assert after_redefine.promoted_calls > after_first.promoted_calls
else
    @assert how == :interpreted
    @assert after_first.force == before.force + 1
    @assert after_first.never == before.never + 1 && after_first.disabled == 0
    @assert after_first.promotions == before.promotions

    for i in 1:64
        @assert WebJITTarget.f(i) == i + 1
    end
    @assert JITStats.stats().requests == after_first.requests
    @assert JITStats.how(WebJITTarget.f, (Int,)) == :interpreted
    println("JIT continued interpreted without retrying")
end

println("JIT done")
