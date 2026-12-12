# This file is a part of Julia. License is MIT: https://julialang.org/license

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
    mi = Base.method_instance(f, types)
    ci = isdefined(mi, :cache) ? mi.cache : nothing
    while ci !== nothing
        if ci.owner === nothing && ci.min_world <= world <= ci.max_world
            api = ccall(:jl_invoke_api, Cint, (Any,), ci)
            api == 0 || return api
        end
        ci = isdefined(ci, :next) ? ci.next : nothing
    end
    return 0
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

# A new interpreter entry can precede inferred code whose world range has ended.
callee(x) = x + 1
caller(x) = callee(x)
mi = Base.method_instance(caller, (Int,))
world = Base.get_world_counter()
Base.invoke_in_typeinf_world(Base.Compiler.typeinf_ext_toplevel, mi, world,
                             Base.Compiler.SOURCE_MODE_GET_SOURCE, Base.Compiler.TRIM_NO)
callee(x) = x + 2
@assert caller(1) == 3
@assert precompile(mi, world)
@assert entry(caller, (Int,), world) ∉ (0, 4)
@assert Base.invoke_in_world(world, caller, 1) == 2
@assert caller(1) == 3
