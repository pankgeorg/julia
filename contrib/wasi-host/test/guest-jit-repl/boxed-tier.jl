# This file is a part of Julia. License is MIT: https://julialang.org/license

include(joinpath(@__DIR__, "..", "image-dispatch.jl"))

const ensure_sample = ARGS == ["qualify"]
function sample_work()
    start = time_ns()
    while time_ns() - start < 2_000_000
    end
end

struct Shift
    offset::Int
end
shift(x, offset) = x + offset
function (s::Shift)(x)
    ensure_sample && x == 1 && sample_work()
    return shift(x, s.offset)
end

# Keep the call to the image's loop indirect even after the caller tiers up.
struct Mapper
    kernel::Any
end
function batch(m, dest, input, offset)
    for i in 1:16
        m.kernel(Shift(offset), dest, input)
    end
    return sum(dest)
end

mapper = Mapper(map!)
input = collect(1:4096)
dest = similar(input)
expected = sum(input)
mi = Base.method_instance(map!, (Shift, typeof(dest), typeof(input)))
world = Base.get_world_counter()
template = dispatched_entry(mi.def.unspecialized, world)
@assert getfield(template, :invoke, :acquire) in FPTR_BOXED
function specialized(mi, world, template)
    ci = dispatched_entry(mi, world)
    ci === nothing && return false
    ptr = getfield(ci, :specptr, :acquire)
    return ptr != C_NULL && ptr != getfield(template, :specptr, :acquire) &&
           getfield(ci, :invoke, :acquire) ∉ FPTR_UNCOMPILED
end
@assert !specialized(mi, world, template)
for (label, offset) in (("first", 0), ("repeat", 0), ("edit", 1))
    start = time_ns()
    result = batch(mapper, dest, input, offset)
    elapsed = time_ns() - start
    @assert result == expected + length(input) * offset
    println(label, " ns=", elapsed, " result=", result, " specialized=", specialized(mi, world, template))
end
@assert specialized(mi, world, template)
old = dispatched_entry(mi, world)
shift(x, offset) = x + offset + 2
latest = Base.get_world_counter()
@assert old.max_world < latest
@assert batch(mapper, dest, input, 0) == expected + 2 * length(input)
@assert specialized(mi, latest, template)
current = dispatched_entry(mi, latest)
@assert current !== old
@assert Base.invoke_in_world(world, batch, mapper, dest, input, 0) == expected
@assert batch(mapper, dest, input, 0) == expected + 2 * length(input)
@assert dispatched_entry(mi, world) === old
@assert dispatched_entry(mi, latest) === current
@assert Base.invoke_in_world(world, batch, mapper, dest, input, 0) == expected

struct Match{T} <: Function
    value::T
end
function (p::Match)(x)
    ensure_sample && x == 1 && p.value != 1 && sample_work()
    return x == p.value
end
search = Base.method_instance(findnext, (Match{Int}, typeof(input), Int))
other = Base.method_instance(findnext, (Match{Float64}, typeof(input), Int))
world = Base.get_world_counter()
shared = dispatched_entry(search.def.unspecialized, world)
@assert ccall(:jl_invoke_api, Cint, (Any,), shared) == 1
@assert search.def === other.def
# A signature can become expensive after sampling has backed off twice.
for i in 1:160
    @assert findnext(Match(1), input, 1) == 1
end
for i in 1:160
    @assert findnext(Match(4096), input, 1) == 4096
end
@assert specialized(search, world, shared)
@assert findnext(Match(1.0), input, 1) == 1
@assert !specialized(other, world, shared)
@assert findnext(Match(4096), input, 1) == 4096

identity_probe(x::Int) = x
@assert identity_probe(1) == 1
mi = Base.method_instance(identity_probe, (Int,))
held = dispatched_entry(mi, Base.get_world_counter())
@assert ccall(:jl_invoke_api, Cint, (Any,), held) == 4
for i in 1:8
    @assert invoke(identity_probe, held, i) == i
end
@assert dispatched_entry(mi, Base.get_world_counter()) === held
for i in 1:8
    @assert identity_probe(i) == i
end
@assert dispatched_entry(mi, Base.get_world_counter()) !== held
let stats = cglobal(:jl_wasm_tier_stats, UInt64)
    before = unsafe_load(stats, 52)
    value = invoke(identity_probe, held, 1)
    after = unsafe_load(stats, 52)
    @assert value == 1 && after == before
end
println("boxed-tier: pass")
