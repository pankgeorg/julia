# This file is a part of Julia. License is MIT: https://julialang.org/license

@assert ENV["JULIA_WASI_NO_SPAWN"] == "1"
@assert !ispath("/proc") && !ispath("/etc/passwd")
@assert Base.JLOptions().use_compiled_modules == 2
name, cache, depcache, delta, weak = ARGS
step = parse(Int, delta)
origin(m) = Base.pkgorigins[Base.PkgId(m)].cachepath
if name == "WorldDep"
    using WorldDep
    @assert origin(WorldDep) == cache && WorldDep.initializations[] == 1
    @assert WorldDep.work(5) == 5 + step
    GC.gc(true)
    @assert WorldDep.work(7) == 7 + step
elseif name == "WorldPkg"
    using WorldPkg, WorldDep
    @assert origin(WorldPkg) == cache && origin(WorldDep) == depcache
    @assert WorldPkg.initializations[] == WorldDep.initializations[] == 1
    @assert Base.get_extension(WorldPkg, :WorldExt) === nothing
    @assert WorldPkg.caller(5) == 6 + 2step
    @assert WorldPkg.generated(3) == 33 && WorldPkg.rooted(2) == 22
    if weak == "true"
        using PCWeak
        @assert Base.get_extension(WorldPkg, :WorldExt).initializations[] == 1
        @assert WorldPkg.hook(PCWeak.W(1)) == 51
    end
    WorldPkg.cell[] = 70
    GC.gc(true)
    @assert WorldPkg.initializations[] == WorldDep.initializations[] == 1
    @assert WorldPkg.caller(7) == 8 + 2step && WorldPkg.rooted(2) == 72
else
    @assert name == "PCLeaf"
    using PCLeaf
    @assert origin(PCLeaf) == cache && PCLeaf.sumsq(1000) == 333833500
    GC.gc(true)
    @assert PCLeaf.sumsq(3) == 14
end
@assert unsafe_load(cglobal(:jl_wasm_tier_stats, UInt64), 9) == 0
println("PASS ", name)
