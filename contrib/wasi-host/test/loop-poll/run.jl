# This file is a part of Julia. License is MIT: https://julialang.org/license

# run.jl results   the fixtures' results, which the check compares
# run.jl cost      per-iteration and per-call costs, best of five
# run.jl interrupt each long computation prints "START name" and is interrupted
#                  by interrupt.py; "END name ..." follows with how it ended, and
#                  "TRACE name: ..." with the functions in the error's backtrace
# run.jl safety    interrupts where heap values must survive, where nothing may
#                  be allocated, and where none may be delivered
# run.jl exit      with exit_on_sigint, an interrupt in a compiled loop exits
# run.jl stack     recursion through 96 KiB frames ends in StackOverflowError without
#                  writing a canary 64 to 16 KiB below the stack limit, and compiled
#                  code runs after it
# With no-closed-form, the cases that end only once the loop is evaluated in
# closed form are left out.
using .LoopPoll: mix, count, vsum, isum, axpy!, hsum, matvec!, nest, nest_bounded, fib, deep, big, Depth, callloop, short_calls,
    keep_loop, keep_entry, interrupt_bytes, in_gc_safe, deferred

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
    show_cost("short(16) per call", best(() -> short_calls(Int64(10000000), Int64(16)), 10000000))
end

# The function a backtrace entry of compiled or interpreted code names.
function frame_name(code)
    code isa Core.CodeInstance && (code = code.def)
    code isa Core.ABIOverride && (code = code.def)
    code isa Core.MethodInstance || return :unknown
    m = code.def
    return m isa Method ? m.name : :toplevel
end

# The functions in the backtrace of the exception being handled, innermost first.
function trace_names()
    bt, bt2 = ccall(:jl_get_backtrace, Ref{Core.SimpleVector}, ())
    bt = bt::Vector{Ptr{Cvoid}}
    bt2 = bt2::Vector{Any}
    names = Symbol[]
    i, j = 1, 1
    while i <= length(bt)
        ip = bt[i]
        if reinterpret(UInt, ip) == typemax(UInt)
            meta = reinterpret(UInt, bt[i + 1])
            njlvalues = Int(meta & 0x7)
            if njlvalues > 0
                push!(names, frame_name(bt2[j]))
            end
            j += njlvalues
            i += 2 + njlvalues + Int((meta >> 3) & 0x7)
        else
            frames = ccall(:jl_lookup_code_address, Any, (Ptr{Cvoid}, Cint), ip, 0)::Core.SimpleVector
            for f in frames
                push!(names, (f::Core.SimpleVector)[1]::Symbol)
            end
            i += 1
        end
    end
    return names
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
        Core.print("TRACE ", name, ":")
        for n in trace_names()
            Core.print(" ", n)
        end
        Core.println()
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
    interrupted("callloop", () -> callloop(long))
    interrupted("fib-recursion", () -> fib(60))
end

function safety()
    long = 10000000000000
    # first, while the exception stack has not grown yet
    interrupted("interrupt-bytes", () -> interrupt_bytes(long))
    interrupted("keep-loop", () -> keep_loop(long))
    interrupted("keep-entry", () -> keep_entry(Int64(60)))
    interrupted("gc-safe-self", () -> in_gc_safe(Int64(1500)))
    interrupted("deferred-self", () -> deferred(Int64(1500)))
end

# The 16 KiB just below the limit are left for raising the error.
function stack()
    limit = unsafe_load(cglobal(:jl_wasm_stack_limit, Ptr{UInt8}))
    limit == C_NULL && error("the running task has no stack limit")
    lo = limit - 65536
    n = 49152
    for i in 0:(n - 1)
        unsafe_store!(lo + i, 0xa5)
    end
    d = Depth(Int64(0))
    err = try
        big(d, Int64(1))
    catch e
        e
    end
    intact = 0
    for i in 0:(n - 1)
        unsafe_load(lo + i) == 0xa5 && (intact += 1)
    end
    Core.println("big (96 KiB frames): ", err isa Core.StackOverflowError ? "StackOverflowError" : typeof(err),
                 " at depth ", d.n, "; canary 64 to 16 KiB below the stack limit: ", intact, " of ", n, " bytes intact")
    Core.println("after big, mix(1000) = ", mix(Int64(1000)))
end

# Core.ARGS holds the whole command line in the stage-0 world and the script's
# arguments natively
const mode, closed_form = let modes = ("results", "cost", "interrupt", "safety", "exit", "stack"), found = nothing, closed = true
    for i in 1:length(Core.ARGS)
        isassigned(Core.ARGS, i) || continue
        Core.ARGS[i] in modes && (found = Core.ARGS[i])
        Core.ARGS[i] == "no-closed-form" && (closed = false)
    end
    found === nothing ? error("mode: results, cost, interrupt, safety, exit or stack") : (found, closed)
end
function exit_on_interrupt()
    ccall(:jl_exit_on_sigint, Cvoid, (Cint,), 1)
    interrupted("exit", () -> mix(10000000000000))
end

mode == "results" ? results() : mode == "cost" ? cost() : mode == "interrupt" ? interrupt() :
    mode == "safety" ? safety() : mode == "stack" ? stack() : exit_on_interrupt()
Core.println("loop-poll ", mode, ": done")
