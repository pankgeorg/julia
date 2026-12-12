# This file is a part of Julia. License is MIT: https://julialang.org/license

include(joinpath(@__DIR__, "..", "image-dispatch.jl"))

struct Same <: Function
    depth::Int
end
struct Left <: Function
    depth::Int
end
struct Right <: Function
    depth::Int
end

const probe_values = [1]
const method = which(findnext, Tuple{Same, Vector{Int}, Int})
const template = dispatched_entry(method.unspecialized, Base.get_world_counter())
@assert getfield(template, :invoke, :acquire) in FPTR_BOXED
const stats = cglobal(:jl_wasm_tier_stats, UInt64)

function leaf()
    start = time_ns()
    while time_ns() - start < 2_000_000
    end
    return true
end
const search = Ref{Any}(findnext)
descend(p) = search[](p, probe_values, 1) == 1
(p::Same)(x) = p.depth == 0 ? leaf() : descend(Same(p.depth - 1))
(p::Left)(x) = p.depth == 0 ? leaf() : descend(Right(p.depth - 1))
(p::Right)(x) = p.depth == 0 ? leaf() : descend(Left(p.depth - 1))

failed = ARGS == ["fail"]
for constructor in (Same, Left, Right)
    for i in 1:18
        @assert descend(constructor(4))
    end
    mi = Base.method_instance(findnext, (constructor, Vector{Int}, Int))
    ci = dispatched_entry(mi, Base.get_world_counter())
    specialized = ci !== nothing && getfield(ci, :specptr, :acquire) != getfield(template, :specptr, :acquire)
    @assert specialized == !failed
    predicate = constructor(0)
    before = unsafe_load(stats, 52)
    @assert invoke(findnext, template, predicate, probe_values, 1) == 1
    @assert unsafe_load(stats, 52) == before
end

if !failed
    const redefine_world = Base.get_world_counter()
    mi = Base.method_instance(findnext, (Same, Vector{Int}, Int))
    old = dispatched_entry(mi, redefine_world)
    @eval Base function findnext(testf::Function, A, start)
        if testf isa Main.Same && A === Main.probe_values
            return nothing
        end
        return Base.invoke_in_world(Main.redefine_world, findnext, testf, A, start)
    end
    for _ in 1:2
        @assert Base.invokelatest(findnext, Same(0), probe_values, 1) === nothing
        @assert Base.invoke_in_world(redefine_world, findnext, Same(0), probe_values, 1) == 1
        @assert dispatched_entry(mi, redefine_world) === old
    end
end
println("boxed-recursion: pass")
