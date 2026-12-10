# This file is a part of Julia. License is MIT: https://julialang.org/license

let names = split(read(ARGS[3], String))
    ids = map(name -> Base.identify_package(String(name)), names)
    for (name, id) in zip(names, ids)
        id isa Base.PkgId && Base.root_module_exists(id) || error("library is absent at boot: ", name)
    end
    Base._track_dependencies[] = true
    empty!(Base._require_dependencies)
    for (name, id) in zip(names, ids)
        resident = Base.root_module(id)
        Base.require(Base, Symbol(name)) === resident || error("library was replaced at boot: ", id)
    end
    all(dep -> dep[3] == 0 && dep[5] == 0.0, Base._require_dependencies) ||
        error("requiring resident libraries included source files")
    empty!(Base._require_dependencies)
    Base._track_dependencies[] = false
    println("image boot: ", length(ids), " resident libraries, no source loaded")
    if ARGS[4] == "full"
        "REPL" in names || error("full library set must include REPL")
        Base.root_module(Base.identify_package("REPL")) isa Module || error("REPL is absent")
        println("image boot: REPL is resident")
    end
end

using Test
@test 1 + 1 == 2
using Random
@test length(rand(3)) == 3
# Arrays of this length take Random's SIMD path, whose methods call llvmcall.
@test length(rand(1000)) == 1000
@test length(rand(Float32, 100)) == 100
@test length(randn(100)) == 100
@test 0 < sum(rand(1000)) < 1000
println("image boot: Test and Random passed")

include("image-base.jl")
