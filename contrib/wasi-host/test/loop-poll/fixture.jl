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
]

end
