# This file is a part of Julia. License is MIT: https://julialang.org/license

Core.include(Main, joinpath(@__DIR__, "collector.jl"))
Core.include(WasmImageCollect, joinpath(@__DIR__, "base.jl"))
# The build sets WASI_IMAGE_HELD=1 in the guest exactly when it stages held.jl.
get(ENV, "WASI_IMAGE_HELD", "") == "1" && Core.include(WasmImageCollect, joinpath(@__DIR__, "held.jl"))
if any(!isempty, ARGS[6:end])
    Core.include(WasmImageCollect, joinpath(@__DIR__, "precompile-roots.jl"))
end

let profile = ARGS[1]
    Base.__init_build()
    atexit() do
        Base.__uninit_build()
        # The installed image owns none of the build's temporary paths.
        empty!(Base.Filesystem.TEMP_CLEANUP)
        Base.Filesystem.TEMP_CLEANUP_MIN[] = 1024
        Base.Filesystem.TEMP_CLEANUP_MAX[] = 1024
    end
    push!(empty!(LOAD_PATH), "@stdlib")
    Base._track_dependencies[] = true
    names = split(read(profile, String))
    for entry in names
        name = String(entry)
        started = ccall(:jl_clock_now, Float64, ())
        id = Base.identify_package(name)
        id isa Base.PkgId || error("could not identify staged library ", name, " in ", Sys.STDLIB)
        mod = Base.require(Base, Symbol(name))
        Base.maybe_root_module(id) === mod && mod isa Module ||
            error("staged library did not become resident: ", id)
        Core.println("collect: stdlib: ", name, " loaded in ", ccall(:jl_clock_now, Float64, ()) - started, " s")
    end
    for (mod, path, fsize, _, mtime) in Base._require_dependencies
        (fsize == 0 || mtime == 0.0) && continue
        push!(Base._included_files, (mod, path))
    end
    empty!(Base._require_dependencies)
    Base._track_dependencies[] = false
    ccall(:jl_clear_implicit_imports, Cvoid, (Any,), Main)
    Core.println("collect: stdlib: ", length(names), " resident libraries")
    if isdefined(WasmImageCollect, :held_specializations)
        for (name, workload) in (("REPL", "repl-workload.jl"), ("Pkg", "pkg-workload.jl"))
            name in names || continue
            started = ccall(:jl_clock_now, Float64, ())
            Core.include(Main, joinpath(@__DIR__, workload))
            Core.println("collect: stdlib: ", name, " workload ran in ", ccall(:jl_clock_now, Float64, ()) - started, " s")
        end
    end
end

if length(ARGS) > 3 && !isempty(ARGS[4])
    Base.include(Main, ARGS[4])
end

# The image's tasks start with no task-local storage, as a native image's do: the libraries'
# workloads ran before their __init__ (Test's @testset stores Random's unset seed there).
for t in (current_task(), Base.roottask)
    t.storage = nothing
end

# The Base collector refreshes invalidated code in the hook and latest worlds.
let roots = WasmImageCollect.resolve_roots(ARGS[2])
    batch = WasmImageCollect.parse_count(ARGS[3])
    if length(ARGS) > 4 && !isempty(ARGS[5])
        append!(roots, WasmImageCollect.resolve_roots(ARGS[5]))
    end
    if length(ARGS) > 5 && !isempty(ARGS[6])
        append!(roots, WasmImageCollect.resolve_precompile_roots(ARGS[6]))
    end
    if length(ARGS) > 6 && !isempty(ARGS[7])
        append!(roots, WasmImageCollect.project_precompile_roots(ARGS[7]))
    end
    WasmImageCollect.install_collector(WasmImageCollect.Collector(:base, roots, batch), true)
end
