# This file is a part of Julia. License is MIT: https://julialang.org/license

Core.include(Main, joinpath(@__DIR__, "collector.jl"))
Core.include(WasmImageCollect, joinpath(@__DIR__, "base.jl"))

function load_image_stdlibs(profile)
    Base.__init_build()
    atexit(Base.__uninit_build)
    push!(empty!(LOAD_PATH), "@stdlib")
    Base._track_dependencies[] = true
    names = String.(split(read(profile, String)))
    for name in names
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
    return nothing
end

load_image_stdlibs(ARGS[1])
# The Base collector refreshes invalidated code in the hook and latest worlds.
const image_frontend_roots = WasmImageCollect.resolve_roots(ARGS[2])
WasmImageCollect.install_collector(WasmImageCollect.Collector(:base, image_frontend_roots,
    WasmImageCollect.parse_count(ARGS[3])), true)
