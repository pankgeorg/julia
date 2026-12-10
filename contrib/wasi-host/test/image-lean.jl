# This file is a part of Julia. License is MIT: https://julialang.org/license

# Run with the default options on a command that has no compiler. A call reuses image code or
# runs in the interpreter and never asks for inference first, so the compile time Base counts
# (inference included) stays zero across calls that miss the image: methods defined here, a
# task started from one, and Base code reached through dispatch. Explicit type queries (such as
# `show` asks for) also count, so none is made here.

lean_f(x) = x + 1
lean_g(xs) = sum(lean_f, xs)

function lean_check()
    ccall(:jl_get_LLVM_VERSION, UInt32, ()) == 0 || error("the command has a compiler")
    Base.JLOptions().compile_enabled == 1 || error("run with the default compile option")
    Base.cumulative_compile_timing(true)
    before = Base.cumulative_compile_time_ns()[1]
    r = lean_g([1, 2, 3])
    d = Dict(:a => r)
    v = fetch(Threads.@spawn lean_f(41))
    spent = Base.cumulative_compile_time_ns()[1] - before
    Base.cumulative_compile_timing(false)
    (r, d[:a], v) == (9, 9, 42) || error("wrong results: ", (r, d[:a], v))
    spent == 0 || error("calls asked for inference: ", spent / 1e6, " ms of compile time")
    println("lean dispatch: no inference")
end
lean_check()
