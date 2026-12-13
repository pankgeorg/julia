# This file is a part of Julia. License is MIT: https://julialang.org/license

get(ENV, "JULIA_WASI_NO_SPAWN", "") == "1" || error("browser spawning enabled")
DEPOT_PATH[1] == "/home/depot" || error("writable depot precedence changed")
"/wasi-package-depot" in DEPOT_PATH && error("failed bundle changed the depot path")
last(DEPOT_PATH) == "/fallback-depot" || error("source depot missing")
const depot = "/wasi-package-depot"
if ARGS[2] == "collision"
    islink(depot) && readlink(depot) == "/home/fixture-seed" || error("seed link changed")
    readdir(depot) == ["marker.txt"] || error("seed contents changed")
    read(joinpath(depot, "marker.txt"), String) == "seed state" || error("seed data changed")
else
    !ispath(depot) || error("failed bundle left a depot")
end
using PCLeaf
startswith(pathof(PCLeaf), "/fallback-depot/") || error("did not load ordinary package sources")
PCLeaf.sumsq(1000) == 333833500 || error("wrong fallback result")
println("source sum=333833500 mode=", ARGS[2])
flush(stdout)
read(stdin, UInt8)
