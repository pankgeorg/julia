# This file is a part of Julia. License is MIT: https://julialang.org/license

include(joinpath(@__DIR__, "../guest-jit-repl/jitstats.jl"))
# The inspection loop must not itself trigger the eager loop policy.
@eval JITStats Base.Experimental.@compiler_options compile=min
mode, path = ARGS
saved = mode in ("tier", "off", "witness-tier", "witness-off", "shift-tier", "shift-off")
forced = mode == "force"
source = mode in ("corrupt-data", "bypass")
@assert !haskey(Base.loaded_modules, Base.PkgId(Base.UUID("c35602ea-71de-4f12-9978-bb6b11c3406e"), "PCLeaf"))
const counters = cglobal(:jl_wasm_tier_stats, UInt64)
r0 = unsafe_load(counters, 9)
t0 = time_ns()
using PCLeaf
t1 = time_ns()
r1 = unsafe_load(counters, 9)
initial = JITStats.how(PCLeaf.sumsq, (Int,))
@assert (initial === :compiled) == saved
origin = Base.pkgorigins[Base.PkgId(PCLeaf)].cachepath
@assert source ? isnothing(origin) : realpath(origin) == path
r2 = unsafe_load(counters, 9)
t2 = time_ns()
x = PCLeaf.sumsq(1000)
t3 = time_ns()
r3 = unsafe_load(counters, 9)
@assert x == 333833500
GC.gc(true)
r4 = unsafe_load(counters, 9)
@assert PCLeaf.sumsq(1000) == 333833500
r5 = unsafe_load(counters, 9)
final = JITStats.how(PCLeaf.sumsq, (Int,))
println("mode=", mode, " source=", source, " initial=", initial, " final=", final,
        " sum=", x, " load_ns=", t1 - t0, " first_ns=", t3 - t2,
        " requests=", (Int(r0), Int(r1), Int(r2), Int(r3), Int(r4), Int(r5)))
@assert final === (saved || forced ? :compiled : :interpreted)
@assert r1 == r0 && r5 == r4
@assert r3 == r2 + forced
@assert r5 == forced
