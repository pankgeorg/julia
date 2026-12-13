# This file is a part of Julia. License is MIT: https://julialang.org/license

include("/jitstats.jl")
@eval JITStats Base.Experimental.@compiler_options compile=min

get(ENV, "JULIA_WASI_NO_SPAWN", "") == "1" || error("browser spawning enabled")
DEPOT_PATH[1] == "/home/depot" || error("writable depot precedence changed")
last(DEPOT_PATH) == "/wasi-package-depot" || error("missing read-only depot")
const counters = cglobal(:jl_wasm_tier_stats, UInt64)
using PCLeaf
Base.pkgorigins[Base.PkgId(PCLeaf)].cachepath == ARGS[1] || error("did not restore the mounted cache")
JITStats.how(PCLeaf.sumsq, (Int,)) === :compiled || error("saved specialization absent before first call")
PCLeaf.sumsq(1000) == 333833500 || error("wrong first result")
GC.gc(true)
PCLeaf.sumsq(1000) == 333833500 || error("wrong result after GC")
unsafe_load(counters, 9) == 0 || error("backend compiled in the browser")
try
    open(ARGS[1], "w") do io
        write(io, "corruption")
    end
    error("cache is writable")
catch err
    err isa SystemError || rethrow()
end
const home = "/home/project.txt"
if ARGS[2] == "warm"
    read(home, String) == "project state" || error("home was not restored")
else
    write(home, "project state")
end
println("compiled sum=333833500 requests=0 mode=", ARGS[2])
flush(stdout)
read(stdin, UInt8)
