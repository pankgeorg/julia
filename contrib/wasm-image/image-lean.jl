# This file is a part of Julia. License is MIT: https://julialang.org/license

# Run with the default compile option and an empty depot path on a command that has no compiler.
# The launcher enables compile timing before Julia starts. It must stay at zero through startup
# and through calls that miss the image, including a task started from a method defined here.
# Explicit type queries also count.

startup = Base.cumulative_compile_time_ns()[1]

lean_f(x) = x + 1
lean_g(xs) = sum(lean_f, xs)

function lean_check(startup)
    haskey(ENV, "JULIA_WASI_MEASURE_COMPILE_TIME") || error("enable compile timing at startup")
    ccall(:jl_get_LLVM_VERSION, UInt32, ()) == 0 || error("the command has a compiler")
    Base.JLOptions().compile_enabled == 1 || error("run with the default compile option")
    startup == 0 || error("startup asked for inference: ", startup / 1e6, " ms of compile time")
    r = lean_g([1, 2, 3])
    d = Dict(:a => r)
    v = fetch(Threads.@spawn lean_f(41))
    spent = Base.cumulative_compile_time_ns()[1]
    (r, d[:a], v) == (9, 9, 42) || error("wrong results: ", (r, d[:a], v))
    spent == 0 || error("calls asked for inference: ", spent / 1e6, " ms of compile time")
    println("lean startup and dispatch: no inference")
end
lean_check(startup)
