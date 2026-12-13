# This file is a part of Julia. License is MIT: https://julialang.org/license

include(joinpath(@__DIR__, "../guest-jit-repl/jitstats.jl"))
@eval JITStats Base.Experimental.@compiler_options compile=min

const leaf = ARGS[1] == "PCLeaf"
const saved = ARGS[2] == "code"
const source = ARGS[2] == "source"
const lean = ARGS[2] in ("lean", "lean-data")
@assert ENV["JULIA_WASI_NO_SPAWN"] == "1"
@assert Base.JLOptions().use_compiled_modules == 2
@assert !any(id -> id.name in ("PCLeaf", "WorldPkg", "WorldDep"), keys(Base.loaded_modules))
if source || lean
    @assert !("/wasi-package-depot" in DEPOT_PATH) && !ispath("/wasi-package-depot")
end
t0 = time_ns()
if leaf
    using PCLeaf
else
    using WorldPkg
end
t1 = time_ns()
function check_origin(m, i)
    path = Base.pkgorigins[Base.PkgId(m)].cachepath
    @assert (source || ARGS[2] == "lean") ? isnothing(path) : path == ARGS[i]
end
if leaf
    check_origin(PCLeaf, 3)
else
    using WorldDep
    check_origin(WorldPkg, 3)
    check_origin(WorldDep, 4)
    @assert WorldPkg.initializations[] == WorldDep.initializations[] == 1
end
const target = leaf ? PCLeaf.sumsq : WorldPkg.caller
@assert (JITStats.how(target, (Int,)) === :compiled) == saved
t2 = time_ns()
first_result = target(leaf ? 1000 : 5)
t3 = time_ns()
@assert first_result == (leaf ? 333833500 : 26)
if !leaf
    @assert WorldPkg.generated(3) == 33
    @assert WorldPkg.rooted(2) == 22
    WorldPkg.cell[] = 70
end
GC.gc(true)
second = target(leaf ? 3 : 7)
@assert second == (leaf ? 14 : 28)
if !leaf
    @assert WorldPkg.rooted(2) == 72
    @assert WorldPkg.initializations[] == WorldDep.initializations[] == 1
end
@assert JITStats.how(target, (Int,)) === (saved ? :compiled : :interpreted)
if !lean
    @assert unsafe_load(cglobal(:jl_wasm_tier_stats, UInt64), 9) == 0
end
println("PASS ", ARGS[1], " ", ARGS[2], " first=", first_result, " after_gc=", second,
        " using_ns=", t1 - t0, " first_ns=", t3 - t2, " requests=", lean ? "n/a" : "0")
