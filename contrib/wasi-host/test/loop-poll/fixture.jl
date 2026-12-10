# This file is a part of Julia. License is MIT: https://julialang.org/license

# Compiled into an image by the stage-0 guest (collect.jl) and called from run.jl.
module LoopPoll

# Marks the loop as `@simd` does, which the stage-0 Base does not define.
macro simdloop(cond, body)
    esc(Expr(:while, cond, Expr(:block, body, Expr(:loopinfo, Symbol("julia.simdloop"), nothing))))
end

# The scalar loops count in Int64 at both widths.

# A loop LLVM can neither delete nor evaluate in closed form.
function mix(n::Int64)
    i = Int64(0)
    h = Int64(1)
    while i < n
        h = xor(h * 1540483477, i)
        i += 1
    end
    return h
end

# A loop LLVM evaluates in closed form: nothing is left to poll.
function count(n::Int64)
    i = Int64(0)
    while i < n
        i += 1
    end
    return i
end

function vsum(v::Vector{Float64})
    s = 0.0
    i = 1
    n = length(v)
    @simdloop i <= n begin
        @inbounds s += v[i]
        i += 1
    end
    return s
end

function isum(v::Vector{Int})
    s = 0
    i = 1
    n = length(v)
    while i <= n
        @inbounds s += v[i]
        i += 1
    end
    return s
end

function axpy!(y::Vector{Float64}, a::Float64, x::Vector{Float64})
    i = 1
    n = length(y)
    while i <= n
        @inbounds y[i] = a * x[i] + y[i]
        i += 1
    end
    return y
end

# A vectorizable reduction that reads no memory, long enough to interrupt.
function hsum(n::Int64)
    s = Int64(0)
    i = Int64(0)
    while i < n
        s += xor(i, i >> 3)
        i += 1
    end
    return s
end

# y += A * x, A an m-by-n matrix stored by columns.
function matvec!(y::Vector{Float64}, A::Vector{Float64}, x::Vector{Float64}, m::Int, n::Int)
    j = 1
    while j <= n
        @inbounds xj = x[j]
        base = (j - 1) * m
        i = 1
        while i <= m
            @inbounds y[i] += A[base + i] * xj
            i += 1
        end
        j += 1
    end
    return y
end

# Nested loops whose trip counts are both arguments.
function nest(n::Int64, m::Int64)
    s = Int64(0)
    j = Int64(0)
    while j < n
        i = Int64(0)
        while i < m
            s = xor(s * 31, i + j)
            i += 1
        end
        j += 1
    end
    return s
end

# The inner loop runs at most 48 times: only the outer loop polls.
function nest_bounded(n::Int64)
    s = Int64(0)
    i = Int64(0)
    while i < n
        k = Int64(0)
        while k < 48
            s = xor(s * 31, k + i)
            (s & 1023) == 7 && break
            k += 1
        end
        i += 1
    end
    return s
end

# Recursion without loops: it polls at each call.
fib(n::Int) = n < 2 ? n : fib(n - 1) + fib(n - 2)

# Recursion that no transformation turns into a loop: deep enough, it
# overflows the stack.
deep(n::Int64) = n == 0 ? Int64(0) : deep(n - Int64(1)) * Int64(3) + n

# Recursion through frames larger than the 64 KiB a task keeps below its stack
# limit: each frame holds a tuple of 12288 Int64 (96 KiB), indexed by a value
# known only at run time so that it stays in the frame.
mutable struct Depth
    n::Int64
end
let tup = Expr(:call, :tuple)
    for _ in 1:12288
        push!(tup.args, :n)
    end
    Core.eval(LoopPoll, :(function big(d::Depth, n::Int64)
        t = $tup
        k = d.n + Int64(1)
        d.n = k
        return big(d, getfield(t, Int(k % Int64(12288)) + 1))
    end))
end

# A loop that calls a function in each iteration.
@noinline step(h::Int64, i::Int64) = xor(h * Int64(1540483477), i)
function callloop(n::Int64)
    i = Int64(0)
    h = Int64(1)
    while i < n
        h = step(h, i)
        i += Int64(1)
    end
    return h
end

# A short loop that polls, called many times: what it costs per call.
@noinline function short(n::Int64)
    i = Int64(0)
    h = Int64(1)
    while i < n
        h = xor(h * Int64(1540483477), i)
        i += Int64(1)
    end
    return h
end
function short_calls(k::Int64, n::Int64)
    h = Int64(0)
    while k > Int64(0)
        h += short(n)
        k -= Int64(1)
    end
    return h
end

# Heap values only the frames hold.
mutable struct Sink
    x::Any
end
const sink = Sink(nothing)
@noinline fresh(n::Int64) = Int64[n, n + Int64(1)]

# Allocates enough to reuse what a collection frees.
function churn()
    k = 0
    while k < 20000
        sink.x = Int64[-1, -1, -1]
        k += 1
    end
    sink.x = nothing
    return nothing
end

# Where an interrupted loop leaves its result, so that the loop stays inside
# the `try` that catches the interrupt.
const out = Int64[0]

# Values live across an interrupted loop, caught in the same function: a
# collection runs in the handler, then they are used.
function keep_loop(n::Int64)
    a = fresh(n)
    local b
    try
        b = fresh(n + Int64(10))
        i = Int64(0)
        h = Int64(1)
        while i < n
            h = xor(h * Int64(1540483477), i)
            i += Int64(1)
        end
        out[1] = h
        return h
    catch
        ccall(:jl_gc_collect, Cvoid, (Cint,), 1)
        churn()
        return a[1] + a[2] + b[1] + b[2]
    end
end

# Recursion interrupted at the entry of a call, with a heap value passed down.
kfib(n::Int64, v::Vector{Int64}) = n < Int64(2) ? v[1] : kfib(n - Int64(1), v) + kfib(n - Int64(2), v)
function keep_entry(n::Int64)
    v = fresh(Int64(5))
    try
        return kfib(n, v)
    catch
        ccall(:jl_gc_collect, Cvoid, (Cint,), 1)
        churn()
        return v[1] + v[2]
    end
end

# The bytes allocated from the start of an interrupted loop to its handler.
function interrupt_bytes(n::Int64)
    ccall(:jl_gc_diff_total_bytes, Int64, ())
    try
        i = Int64(0)
        h = Int64(1)
        while i < n
            h = xor(h * Int64(1540483477), i)
            i += Int64(1)
        end
        out[1] = h
        return -h
    catch
        return ccall(:jl_gc_diff_total_bytes, Int64, ())
    end
end

@noinline function spin_until(t_end::UInt64)
    while ccall(:jl_hrtime, UInt64, ()) < t_end
    end
    return nothing
end

# An interrupt raised in a GC-safe region, and one raised with signals
# deferred, while a compiled loop polls there for `ms` milliseconds: each is
# delivered only once the region is left.
function in_gc_safe(ms::Int64)
    t_end = ccall(:jl_hrtime, UInt64, ()) + UInt64(ms) * UInt64(1000000)
    state = ccall(:jl_gc_safe_enter, Int8, ())
    ccall(:jl_wasm_interrupt, Cvoid, ())
    spin_until(t_end)
    ccall(:jl_gc_safe_leave, Cvoid, (Int8,), state)
    return mix(Int64(10000000000000))
end
function deferred(ms::Int64)
    t_end = ccall(:jl_hrtime, UInt64, ()) + UInt64(ms) * UInt64(1000000)
    ccall(:jl_sigatomic_begin, Cvoid, ())
    ccall(:jl_wasm_interrupt, Cvoid, ())
    spin_until(t_end)
    ccall(:jl_sigatomic_end, Cvoid, ())
    return mix(Int64(10000000000000))
end

const roots = Any[
    Tuple{typeof(mix), Int64},
    Tuple{typeof(count), Int64},
    Tuple{typeof(vsum), Vector{Float64}},
    Tuple{typeof(isum), Vector{Int}},
    Tuple{typeof(axpy!), Vector{Float64}, Float64, Vector{Float64}},
    Tuple{typeof(hsum), Int64},
    Tuple{typeof(matvec!), Vector{Float64}, Vector{Float64}, Vector{Float64}, Int, Int},
    Tuple{typeof(nest), Int64, Int64},
    Tuple{typeof(nest_bounded), Int64},
    Tuple{typeof(fib), Int},
    Tuple{typeof(deep), Int64},
    Tuple{typeof(big), Depth, Int64},
    Tuple{typeof(callloop), Int64},
    Tuple{typeof(step), Int64, Int64},
    Tuple{typeof(fresh), Int64},
    Tuple{typeof(short), Int64},
    Tuple{typeof(short_calls), Int64, Int64},
    Tuple{typeof(churn)},
    Tuple{typeof(keep_loop), Int64},
    Tuple{typeof(kfib), Int64, Vector{Int64}},
    Tuple{typeof(keep_entry), Int64},
    Tuple{typeof(interrupt_bytes), Int64},
    Tuple{typeof(spin_until), UInt64},
    Tuple{typeof(in_gc_safe), Int64},
    Tuple{typeof(deferred), Int64},
]

end
