# This file is a part of Julia. License is MIT: https://julialang.org/license

include(joinpath(@__DIR__, "../guest-jit-repl/jitstats.jl"))
@eval JITStats Base.Experimental.@compiler_options compile=min
mode = only(ARGS)
stale = mode == "stale"
online = mode == "jit"
badroot = mode == "badroot"
const noise = [zeros(UInt8, 1024) for _ in 1:(mode == "shift" ? 6000 : 0)]
const counters = cglobal(:jl_wasm_tier_stats, UInt64)
requests() = Int(unsafe_load(counters, 9))
compiled(f) = JITStats.how(f, (Int,)) === :compiled

if mode == "shift"
    using PCWeak
end
if stale
    using WorldDep
    @eval WorldDep work(x::Int) = x + 100
end
using WorldPkg
using WorldDep
println("loaded ", mode, " requests=", requests(), " saved=", map(compiled,
    (WorldPkg.caller, WorldPkg.rooted, WorldPkg.generated, WorldPkg.aliased, WorldPkg.unresolved)))
compiled(WorldPkg.caller) == !stale || error("caller admission")
compiled(WorldPkg.rooted) == !badroot && compiled(WorldPkg.generated) || error("independent entries")
!compiled(WorldPkg.aliased) && !compiled(WorldPkg.unresolved) || error("unsupported entries")
if !stale
    saved = Base.method_instance(WorldPkg.caller, (Int,)).cache
    saved.inferred isa String && saved.invoke != C_NULL || error("missing saved entry")
    entry = saved.invoke
end
before = requests()
WorldPkg.caller(5) == (stale ? 206 : 26) || error("first call")
if online
    requests() > before && compiled(WorldDep.work) || error("callee did not compile")
    saved.invoke == entry || error("JIT replaced saved caller")
end
WorldPkg.rooted(2) == 22 || error("initial literal")
WorldPkg.generated(3) == 33 || error("generated")
WorldPkg.cell[] = 70
GC.gc(true)
WorldPkg.rooted(2) == 72 || error("mutable literal")
WorldPkg.aliased(4) == 44 && WorldPkg.unresolved(6) == 66 || error("fallback")
using PCWeak
ext = Base.get_extension(WorldPkg, :WorldExt)
ext !== nothing && WorldPkg.hook(PCWeak.W(1)) == 51 || error("extension")
for m in (WorldDep, WorldPkg, ext)
    m.initializations[] == 1 || error("initializer")
    !isnothing(Base.pkgorigins[Base.PkgId(m)].cachepath) || error("cache origin")
end
if !stale
    try
        WorldPkg.caller(-1)
        error("missing throw")
    catch e
        e isa ErrorException && e.msg == "through saved caller" || rethrow()
        bt = catch_backtrace()
        GC.gc(true)
        frames = stacktrace(bt)
        println("trace ", map(f -> f.func, frames[1:min(end, 6)]))
        any(f -> f.func == :caller && endswith(String(f.file), "WorldPkg.jl"), frames) || error("missing frame")
    end
    try
        WorldPkg.caller(-2)
        error("missing overflow")
    catch e
        e isa StackOverflowError || rethrow()
        println("caught overflow")
    end
    GC.gc(true)
    WorldPkg.caller(7) == 28 || error("recovery")
    task = @async WorldPkg.caller(-3)
    yield()
    istaskstarted(task) && !istaskdone(task) || error("task did not suspend")
    @eval WorldDep work(x::Int) = x + 100
    saved.max_world < Base.get_world_counter() || error("stale caller remains valid")
    saved.invoke == entry || error("retired old entry")
    Base.invokelatest(WorldPkg.caller, 5) == 206 || error("new world")
    GC.gc(true)
    notify(WorldDep.resume)
    fetch(task) == 18 || error("old world")
    println("suspended=18 latest=206")
end
online || requests() == 0 || error("unexpected compilation")
println("passed ", mode, " requests=", requests())
