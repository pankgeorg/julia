# This file is a part of Julia. License is MIT: https://julialang.org/license

include(joinpath(@__DIR__, "../guest-jit-repl/jitstats.jl"))
# The inspection loop must not itself trigger the eager loop policy.
@eval JITStats Base.Experimental.@compiler_options compile=min
mode, path = ARGS
saved = mode in ("tier", "off", "witness-tier", "witness-off", "shift-tier", "shift-off")
forced = mode == "force"
source = mode in ("corrupt-data", "bypass")
!haskey(Base.loaded_modules, Base.PkgId(Base.UUID("c35602ea-71de-4f12-9978-bb6b11c3406e"), "PCLeaf")) || error("package already loaded")
const counters = cglobal(:jl_wasm_tier_stats, UInt64)
r0 = unsafe_load(counters, 9)
t0 = time_ns()
using PCLeaf
t1 = time_ns()
r1 = unsafe_load(counters, 9)
initial = JITStats.how(PCLeaf.sumsq, (Int,))
(initial === :compiled) == saved || error("unexpected initial specialization")
origin = Base.pkgorigins[Base.PkgId(PCLeaf)].cachepath
(source ? isnothing(origin) : realpath(origin) == path) || error("unexpected cache origin")
r2 = unsafe_load(counters, 9)
t2 = time_ns()
x = PCLeaf.sumsq(1000)
t3 = time_ns()
r3 = unsafe_load(counters, 9)
x == 333833500 || error("wrong first result")
GC.gc(true)
r4 = unsafe_load(counters, 9)
PCLeaf.sumsq(1000) == 333833500 || error("wrong result after GC")
r5 = unsafe_load(counters, 9)
final = JITStats.how(PCLeaf.sumsq, (Int,))
println("mode=", mode, " source=", source, " initial=", initial, " final=", final,
        " sum=", x, " load_ns=", t1 - t0, " first_ns=", t3 - t2,
        " requests=", (Int(r0), Int(r1), Int(r2), Int(r3), Int(r4), Int(r5)))
final === (saved || forced ? :compiled : :interpreted) || error("unexpected final specialization")
r1 == r0 && r5 == r4 || error("backend request during import or GC repeat")
r3 == r2 + forced || error("unexpected first-call request count")
r5 == forced || error("unexpected total backend requests")
