# This file is a part of Julia. License is MIT: https://julialang.org/license

include(joinpath(@__DIR__, "../guest-jit-repl/jitstats.jl"))
mode = only(ARGS)
using PIProbe
before = JITStats.stats().requests
@assert endswith(Base.pkgorigins[Base.PkgId(PIProbe)].cachepath, ".ji")
@assert PIProbe.n[] == 1
compiled = mode in ("load", "shift")
for f in (PIProbe.f, PIProbe.g)
    @assert (JITStats.how(f, (Int,)) == :compiled) == compiled
end
mode == "compete" && @assert JITStats.how(PIProbe.g, (Int,)) == :interpreted
@assert PIProbe.f(1000) == 1001
@assert PIProbe.g(1000) == 1002
GC.gc(true)
@assert PIProbe.f(5) == 6 && PIProbe.g(5) == 7
requests = JITStats.stats().requests - before
if mode == "rollback"
    @assert requests > 0
    @assert JITStats.how(PIProbe.f, (Int,)) == :compiled
else
    @assert requests == 0
end
if compiled
    old = Base.get_world_counter()
    @eval PIProbe f(x::Int) = x + 7
    GC.gc(true)
    @assert Base.invoke_in_world(old, PIProbe.f, 3) == 4
    @assert Base.invokelatest(PIProbe.f, 3) == 10
end
println("dispatch ", mode, " init=", PIProbe.n[], " requests=", requests, " GC passed")
