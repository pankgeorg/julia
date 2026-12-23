# This file is a part of Julia. License is MIT: https://julialang.org/license

@assert Core.ARGS[end - 1] == "--output-wasm-seed"
@assert Core.ARGS[end] == "--reproducible-image"
@assert ccall(:jl_clock_now, Float64, ()) > 1_000_000_000
Core.println("seed boot: script arguments leave the host wall clock live")
