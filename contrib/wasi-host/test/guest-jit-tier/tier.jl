# This file is a part of Julia. License is MIT: https://julialang.org/license

# Workloads for tier.cpp's `workloads` mode: each `w_*` function is timed on its first call
# and then repeatedly, under the policy the mode sets. They use only what the compiler's own
# Base defines, so they run in the images that have no more than that.

# a numeric loop
function w_loop(n::Int)
    s = 0.0
    for i in 1:n
        s += 1.0 / Float64(i)
    end
    return s
end

# a recursive function
w_fib(n::Int) = n < 2 ? n : w_fib(n - 1) + w_fib(n - 2)

# string building: decimal digits appended to a growing buffer
function w_digits!(buf::Vector{UInt8}, i::Int)
    start = length(buf) + 1
    while true
        push!(buf, UInt8(48 + i % 10))
        i = div(i, 10)
        i == 0 && break
    end
    reverse!(buf, start, length(buf))
    return buf
end
function w_str(n::Int)
    buf = UInt8[]
    for i in 1:n
        w_digits!(buf, i)
        push!(buf, UInt8(44))
    end
    h = 0
    for b in buf
        h = (h * 31 + b) % 1000003
    end
    return (length(buf), h)
end

# a small generic program with many methods
abstract type WShape end
struct WSq <: WShape
    a::Float64
end
struct WRect <: WShape
    a::Float64
    b::Float64
end
struct WCirc <: WShape
    r::Float64
end
struct WTri <: WShape
    b::Float64
    h::Float64
end
w_area(s::WSq) = s.a * s.a
w_area(s::WRect) = s.a * s.b
w_area(s::WCirc) = 3.141592653589793 * s.r * s.r
w_area(s::WTri) = 0.5 * s.b * s.h
w_scale(s::WSq, k::Float64) = WSq(s.a * k)
w_scale(s::WRect, k::Float64) = WRect(s.a * k, s.b * k)
w_scale(s::WCirc, k::Float64) = WCirc(s.r * k)
w_scale(s::WTri, k::Float64) = WTri(s.b * k, s.h * k)
w_make(i::Int) = (k = i % 4; k == 0 ? WSq(i) : k == 1 ? WRect(i, 2.0) : k == 2 ? WCirc(1.0 * i) : WTri(i, 3.0))
function w_generic(n::Int)
    shapes = WShape[]
    for i in 1:n
        push!(shapes, w_make(i))
    end
    total = 0.0
    for s in shapes
        total += w_area(w_scale(s, 2.0))
    end
    return total
end

const WORKLOADS = [
    ("loop", () -> w_loop(20000)),
    ("fib", () -> w_fib(18)),
    ("string", () -> w_str(2000)),
    ("generic", () -> w_generic(2000)),
]
