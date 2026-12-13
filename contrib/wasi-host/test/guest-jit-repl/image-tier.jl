# This file is a part of Julia. License is MIT: https://julialang.org/license

include(joinpath(@__DIR__, "..", "image-dispatch.jl"))

# Run with the compiler command and its default settings. The indirect call keeps the
# generated method in Base visible to dispatch even when the loop itself is compiled.
struct TupleKernel
    build::Any
end

function batch(kernel, offset)
    total = 0
    for i in 1:1000
        total += kernel.build(Base.Returns(i + offset), Val(4))[4]
    end
    return total
end

function entry(f, types, world = Base.get_world_counter())
    ci = dispatched_entry(Base.method_instance(f, types), world)
    ci === nothing && return 0
    invoke = getfield(ci, :invoke, :acquire)
    api = ccall(:jl_invoke_api, Cint, (Any,), ci)
    @assert (invoke in FPTR_UNCOMPILED) == (api == 4)
    return api
end

kernel = TupleKernel(ntuple)
for (label, offset) in (("first", 0), ("repeat", 0), ("edit", 1))
    start = time_ns()
    result = batch(kernel, offset)
    elapsed = time_ns() - start
    @assert result == 500500 + 1000 * offset
    println(label, " ns=", elapsed, " result=", result)
end
hot = entry(ntuple, (Base.Returns{Int}, Val{4}))
println("hot api=", hot)

hinted = Int[]
ax = axes(zeros(2))
for (f, n) in ((Base.Fix1(getindex, ax), Val(1)), (Base.Returns(ax), Val(2)), (Base.Returns(ax), Val(3)))
    types = (typeof(f), typeof(n))
    expected = kernel.build(f, n)
    before = entry(ntuple, types)
    @assert precompile(ntuple, types)
    after = entry(ntuple, types)
    println("hint ", n, " api=", before, " -> ", after)
    @assert kernel.build(f, n) == expected
    push!(hinted, after)
end
@assert hot ∉ (0, 4)
@assert all(api -> api ∉ (0, 4), hinted)

const calls = Ref(0)
counted(x) = (calls[] += 1; x + 1)
@assert precompile(counted, (Int,))
@assert calls[] == 0
@assert entry(counted, (Int,)) ∉ (0, 4)
@assert counted(2) == 3 && calls[] == 1

callee(x::Int) = x + 1
caller(x::Int) = callee(x)
mi = Base.method_instance(caller, (Int,))
world = Base.get_world_counter()
Base.invoke_in_typeinf_world(Base.Compiler.typeinf_ext_toplevel, mi, world,
                             Base.Compiler.SOURCE_MODE_GET_SOURCE, Base.Compiler.TRIM_NO)
callee(x::Int) = x + 2
latest = Base.get_world_counter()
@assert caller(1) == 3
fallback = dispatched_entry(mi, latest)
bounds = (fallback.min_world, fallback.max_world)
if Sys.KERNEL === :WASI
    @assert entry(caller, (Int,), latest) == 4
end
@assert precompile(mi, world)
compiled = dispatched_entry(mi, world)
@assert entry(caller, (Int,), world) ∉ (0, 4)
@assert compiled.max_world < latest
@assert dispatched_entry(mi, latest) === fallback
@assert (fallback.min_world, fallback.max_world) == bounds
@assert Base.invoke_in_world(world, caller, 1) == 2
@assert caller(1) == 3
@assert dispatched_entry(mi, latest) === fallback
@assert dispatched_entry(mi, world) === compiled
@assert Base.invoke_in_world(world, caller, 1) == 2

const_callee(x::Int) = 12
const_caller(x::Int) = const_callee(x)
mi = Base.method_instance(const_caller, (Int,))
world = Base.get_world_counter()
cached = Base.invoke_in_typeinf_world(Base.Compiler.typeinf_ext_toplevel, mi, world,
                                     Base.Compiler.SOURCE_MODE_GET_SOURCE, Base.Compiler.TRIM_NO)
const_callee(x::Int) = 13
latest = Base.get_world_counter()
@assert const_caller(1) == 13
fallback = dispatched_entry(mi, latest)
if Sys.KERNEL === :WASI
    @assert entry(const_caller, (Int,), latest) == 4
    @assert dispatched_entry(mi, world) === cached
end
@assert cached.max_world < latest
@assert ccall(:jl_invoke_api, Cint, (Any,), cached) == 2
@assert precompile(mi, world)
@assert dispatched_entry(mi, world) === cached
@assert dispatched_entry(mi, latest) === fallback
@assert Base.invoke_in_world(world, const_caller, 1) == 12
@assert const_caller(1) == 13
@assert dispatched_entry(mi, world) === cached
@assert Base.invoke_in_world(world, const_caller, 1) == 12

if Sys.KERNEL === :WASI
    struct Offset{T}
        value::T
    end
    update(x::Int, y) = x + y
    (op::Offset)(x) = update(x, op.value)
    mi = Base.method_instance(map!, (Offset{Int}, Vector{Int}, Vector{Int}))
    input = [1, 2]
    dest = similar(input)
    world = Base.get_world_counter()
    Base.invoke_in_typeinf_world(Base.Compiler.typeinf_ext_toplevel, mi, world,
                                 Base.Compiler.SOURCE_MODE_GET_SOURCE, Base.Compiler.TRIM_NO)
    update(x::Int, y) = x + y + 1
    latest = Base.get_world_counter()
    @assert precompile(mi, world)
    compiled = dispatched_entry(mi, world)
    @assert compiled.max_world < latest
    @assert map!(Offset(2), dest, input) == [4, 5]
    fallback = dispatched_entry(mi, latest)
    @assert ccall(:jl_invoke_api, Cint, (Any,), fallback) == 3
    @assert dispatched_entry(mi, world) === compiled
    @assert Base.invoke_in_world(world, map!, Offset(2), dest, input) == [3, 4]
    @assert map!(Offset(2), dest, input) == [4, 5]
    @assert dispatched_entry(mi, latest) === fallback
    @assert dispatched_entry(mi, world) === compiled
end
