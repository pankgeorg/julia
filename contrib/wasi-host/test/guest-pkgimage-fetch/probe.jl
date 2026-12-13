# This file is a part of Julia. License is MIT: https://julialang.org/license

include(joinpath(@__DIR__, "../guest-jit-repl/jitstats.jl"))
@eval JITStats Base.Experimental.@compiler_options compile=min

const mode, name, expected = ARGS
const saved = expected == "code"
const original_depots = copy(DEPOT_PATH)
@assert ENV["JULIA_PKG_PRECOMPILE_AUTO"] == "0"
@assert ENV["JULIA_PKG_OFFLINE"] == "true"
@assert Base.JLOptions().use_compiled_modules == (mode == "background" ? 1 : 2)
if mode == "warmup"
    using Pkg
    @assert Base.identify_package(name) === nothing
    Pkg.add(name)
end
const id = Base.identify_package(name)
@assert !haskey(Base.loaded_modules, id)
if mode in ("borrow-hit", "borrow-miss", "borrow-interrupt")
    const entered, resume = Base.Event(), Base.Event()
    push!(LOAD_PATH, @__DIR__)
    borrower = current_task()
    owner = @async begin
        m = Base.require(Main, :PausedSource)
        mode == "borrow-interrupt" && schedule(borrower, InterruptException(); error=true)
        m
    end
    wait(entered)
    @assert Base.LOADING_CACHE[] !== nothing
    notify(resume)
    direct = try
        Base.require(id)
    catch e
        mode == "borrow-interrupt" && e isa InterruptException || rethrow()
        nothing
    end
    @assert istaskdone(owner) && nameof(fetch(owner)) == :PausedSource
    @assert Base.LOADING_CACHE[] === nothing
    pop!(LOAD_PATH)
    @assert (@__DIR__) ∉ Base.load_path()
    if mode == "borrow-interrupt"
        @assert direct === nothing && !haskey(Base.loaded_modules, id)
        println("PASS ", mode)
        exit()
    end
    @assert direct === Base.root_module(id)
end
if mode == "background"
    const paused, release = Ref(false), Ref(false)
    Base.CACHE_FETCH_HOOK[] = function (pkg, path)
        pkg == id || return false
        paused[] = true
        timedwait(() -> release[], 30)
        return false
    end
    background = @async Base.Precompilation.precompilepkgs([id]; strict=true)
    direct = try
        @assert timedwait(() -> paused[] || istaskdone(background), 30) == :ok
        @assert Base.Precompilation.is_package_pending(id)
        loaded = Base.require(id)
        @assert Base.Precompilation.is_package_pending(id)
        @assert Base.pkgorigins[id].cachepath !== nothing
        loaded
    finally
        Base.CACHE_FETCH_HOOK[] = nothing
        release[] = true
    end
    wait(background)
    @assert Base.require(id) === direct
elseif mode == "incompatible"
    using WorldDep
    @assert Base.pkgorigins[Base.PkgId(WorldDep)].cachepath === nothing
elseif mode == "warmup"
    @assert Base.warmup_pkgimage(id)
    @assert !haskey(Base.loaded_modules, id)
elseif mode in ("concurrent", "changed", "race", "initializing")
    const saw_waiter = Ref(false)
    function wait_during_init()
        waiting() = Base.@lock Base.require_lock !isempty(Base.package_locks[id][2].waitq)
        @assert timedwait(waiting, 10) == :ok
        saw_waiter[] = true
    end
    task = @async begin
        sleep(0.05)
        @assert !islocked(Base.require_lock) && !haskey(Base.package_locks, id)
        if mode == "changed"
            project = dirname(Base.active_project())
            write(joinpath(project, "Manifest.toml"), read(joinpath(project, "replacement")))
        elseif mode == "initializing"
            path = Base.locate_package(id)
            write(path, replace(read(path, String), "initializations[] += 1" =>
                "initializations[] += 1; Main.wait_during_init()"))
            Base.require(id)
        elseif mode == "race"
            Base.require(Base.identify_package("WorldDep"))
            Base.require(id)
        else
            Base.require(id)
        end
    end
end

const started = time_ns()
if name == "PCLeaf"
    using PCLeaf
else
    using WorldPkg
end
const elapsed = time_ns() - started
if mode in ("concurrent", "changed", "race", "initializing")
    result = fetch(task)
    mode == "initializing" && @assert saw_waiter[]
    mode != "changed" && @assert result === WorldPkg
end
const target = name == "PCLeaf" ? PCLeaf.sumsq : WorldPkg.caller
const origin = Base.pkgorigins[id].cachepath
@assert saved == (origin !== nothing)
@assert (JITStats.how(target, (Int,)) === :compiled) == saved
const answer = target(name == "PCLeaf" ? 1000 : 5)
@assert answer == (name == "PCLeaf" ? 333833500 : mode == "changed" ? 28 : 26)
if name == "WorldPkg"
    using WorldDep
    @assert WorldPkg.initializations[] == WorldDep.initializations[] == 1
    @assert saved == (Base.pkgorigins[Base.PkgId(WorldDep)].cachepath !== nothing)
    if mode == "wait"
        using PCWeak
        @assert Base.get_extension(WorldPkg, :WorldExt).initializations[] == 1
        @assert WorldPkg.hook(PCWeak.W(1)) == 51
    end
end
if mode == "timeout"
    sleep(1)
    @assert elapsed < 900_000_000
end
GC.gc(true)
@assert Base.require(id) === Base.root_module(id)
@assert (JITStats.how(target, (Int,)) === :compiled) == saved
@assert Base.pkgorigins[id].cachepath == origin && DEPOT_PATH == original_depots
@assert unsafe_load(cglobal(:jl_wasm_tier_stats, UInt64), 9) == 0
println("PASS ", mode, " ", name, " ", expected, " first=", answer,
        " require_ms=", elapsed / 1e6, " requests=0 cache=", origin)
