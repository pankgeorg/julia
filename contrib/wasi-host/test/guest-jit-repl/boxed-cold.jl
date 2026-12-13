# This file is a part of Julia. License is MIT: https://julialang.org/license

include(joinpath(@__DIR__, "..", "image-dispatch.jl"))

struct OneShot{N} <: Function end
(::OneShot)(x) = x == 1

function specializations(method)
    specs = method.specializations
    candidates = specs isa Core.SimpleVector ? specs : (specs,)
    return count(candidates) do mi
        mi isa Core.MethodInstance && mi.specTypes isa DataType &&
            length(mi.specTypes.parameters) == 4 && mi.specTypes.parameters[2] <: OneShot
    end
end

const stats = cglobal(:jl_wasm_tier_stats, UInt64)
const config = cglobal(:jl_wasm_tier_config, UInt32)
const method = which(findnext, Tuple{OneShot{0}, Vector{Int}, Int})
const template = dispatched_entry(method.unspecialized, Base.get_world_counter())
@assert getfield(template, :invoke, :acquire) in FPTR_BOXED

function check(n)
    # Construct and call the predicates before measuring the template's retained memory.
    predicates = Any[OneShot{i}() for i in 1:n]
    for predicate in predicates
        @assert predicate(1)
    end
    input = [1]
    args = Any[nothing, input, 1]
    initial = specializations(method)
    i = 0
    for limit in (0, 100, 500, n)
        while i < limit
            i += 1
            args[1] = predicates[i]
            @assert ccall(:jl_invoke, Any, (Any, Ptr{Any}, UInt32, Any),
                          findnext, args, 3, method.unspecialized) == 1
            @assert invoke(findnext, template, predicates[i], input, 1) == 1
        end
        GC.gc(true)
        live = Base.gc_live_bytes()
        held = specializations(method)
        println("signatures=", limit, " instances=", held, " live_bytes=", live,
                " counters=", unsafe_load(stats, 5), " requests=", unsafe_load(stats, 9))
        @assert held == initial
        @assert unsafe_load(stats, 5) <= unsafe_load(config, 8) == 2
        @assert unsafe_load(stats, 9) == 0
    end
end
check(isempty(ARGS) ? 2000 : parse(Int, only(ARGS)))
println("boxed-cold: pass")
