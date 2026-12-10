# This file is a part of Julia. License is MIT: https://julialang.org/license

module PCLeaf

struct Point
    x::Float64
    y::Float64
end

norm2(p::Point) = p.x^2 + p.y^2

function sumsq(n::Int)
    s = 0
    for i in 1:n
        s += i * i
    end
    return s
end

const TAG = "leaf-1"

precompile(sumsq, (Int,))
precompile(norm2, (Point,))

end
