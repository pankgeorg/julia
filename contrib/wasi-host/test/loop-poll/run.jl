# This file is a part of Julia. License is MIT: https://julialang.org/license

# run.jl results   the fixtures' results, which the check compares
# run.jl cost      per-iteration and per-call costs, best of five
# run.jl interrupt each long computation prints "START name" and is interrupted
#                  by interrupt.py; "END name ..." follows with how it ended
# With no-closed-form, the cases that end only once the loop is evaluated in
# closed form are left out.
using .LoopPoll: mix, count, vsum, isum, axpy!, hsum, matvec!, nest, nest_bounded, fib, deep

now_ns() = ccall(:jl_hrtime, UInt64, ())
ms_since(t0) = Int(div(now_ns() - t0, UInt64(1000000)))

function results()
    Core.println("mix(1000) = ", mix(Int64(1000)))
    closed_form && Core.println("count(10^18) = ", count(1000000000000000000))
    v = Vector{Float64}(undef, 1000)
    w = Vector{Int}(undef, 1000)
    for i in 1:1000
        v[i] = i / 4
        w[i] = 3i
    end
    Core.println("vsum = ", vsum(v), ", isum = ", isum(w))
    y = Vector{Float64}(undef, 1000)
    for i in 1:1000
        y[i] = 1.0
    end
    axpy!(y, 2.0, v)
    Core.println("axpy! y[1000] = ", y[1000])
    Core.println("hsum(1000) = ", hsum(Int64(1000)))
    A = Vector{Float64}(undef, 12)
    for i in 1:12
        A[i] = i
    end
    x = Vector{Float64}(undef, 4)
    for i in 1:4
        x[i] = 1.0
    end
    y3 = Vector{Float64}(undef, 3)
    for i in 1:3
        y3[i] = 0.0
    end
    matvec!(y3, A, x, 3, 4)
    Core.println("matvec! = ", y3[1], " ", y3[2], " ", y3[3])
    Core.println("nest(30, 40) = ", nest(Int64(30), Int64(40)), ", nest_bounded(1000) = ", nest_bounded(Int64(1000)))
    Core.println("fib(20) = ", fib(20))
    Core.println("deep(100) = ", deep(Int64(100)))
    # twice: the first overflow leaves the stack check working
    for round in 1:2
        try
            Core.println("deep(10^9) returned ", deep(Int64(1000000000)))
        catch err
            Core.println("deep(10^9): ", err isa Core.StackOverflowError ? "StackOverflowError" : typeof(err))
        end
    end
end

# best of five, in ns per unit
function best(f, units)
    t = typemax(UInt64)
    for _ in 1:5
        t0 = now_ns()
        f()
        t = min(t, now_ns() - t0)
    end
    return t / units
end

show_cost(name, ns) = Core.println("cost ", name, ": ", ns, " ns")

function cost()
    n = Int64(100000000)
    show_cost("mix per iteration", best(() -> mix(n), n))
    show_cost("count per iteration", best(() -> count(n), n))
    len = 1048576
    v = Vector{Float64}(undef, len)
    for i in 1:len
        v[i] = i
    end
    show_cost("vsum per element", best(() -> for _ in 1:50; vsum(v); end, 50 * len))
    m = 1024
    A = Vector{Float64}(undef, m * m)
    for i in 1:(m * m)
        A[i] = i
    end
    x = Vector{Float64}(undef, m)
    y = Vector{Float64}(undef, m)
    for i in 1:m
        x[i] = 1.0
        y[i] = 0.0
    end
    show_cost("matvec! per element", best(() -> for _ in 1:20; matvec!(y, A, x, m, m); end, 20 * m * m))
    show_cost("nest per inner iteration", best(() -> nest(Int64(1000), Int64(100000)), 100000000))
    calls = 2 * fib(31) - 1  # calls fib(30) makes
    show_cost("fib per call", best(() -> fib(30), calls))
end

function interrupted(name, f)
    Core.println("START ", name)
    t0 = now_ns()
    try
        r = f()
        Core.println("END ", name, " after ", ms_since(t0), " ms: returned ", r)
    catch err
        Core.println("END ", name, " after ", ms_since(t0), " ms: ",
                     err isa InterruptException ? "InterruptException" : typeof(err))
    end
end

function interrupt()
    # finishes at once: the loop is evaluated in closed form
    if closed_form
        Core.println("START count-deleted")
        t0 = now_ns()
        r = count(1000000000000000000)
        Core.println("END count-deleted after ", ms_since(t0), " ms: returned ", r)
    end
    long = 10000000000000
    interrupted("mix", () -> mix(long))
    interrupted("hsum-vectorizable", () -> hsum(long))
    interrupted("nest", () -> nest(Int64(10000000), Int64(10000000)))
    interrupted("nest-bounded", () -> nest_bounded(long))
    interrupted("fib-recursion", () -> fib(60))
end

# Core.ARGS holds the whole command line in the stage-0 world and the script's
# arguments natively
const mode, closed_form = let modes = ("results", "cost", "interrupt"), found = nothing, closed = true
    for i in 1:length(Core.ARGS)
        isassigned(Core.ARGS, i) || continue
        Core.ARGS[i] in modes && (found = Core.ARGS[i])
        Core.ARGS[i] == "no-closed-form" && (closed = false)
    end
    found === nothing ? error("mode: results, cost or interrupt") : (found, closed)
end
mode == "results" ? results() : mode == "cost" ? cost() : interrupt()
Core.println("loop-poll ", mode, ": done")
