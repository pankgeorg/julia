# This file is a part of Julia. License is MIT: https://julialang.org/license

module PCLeaf

struct Point
    x::Float64
    y::Float64
end

norm2(p::Point) = p.x^2 + p.y^2

# The check edits TAG and BIAS together; a dependent's cached code that kept the old BIAS
# gives a different total.
const TAG = "leaf-1"
const BIAS = 0

# For n <= 1000 and BIAS <= 1 every partial sum fits in 32 bits (at most 333_834_500).
# Not inlined, so that its own specialization is what a caller runs.
@noinline function sumsq(n::Int)
    s = 0
    for i in 1:n
        s += i * i + BIAS
    end
    return s
end

precompile(sumsq, (Int,))
precompile(norm2, (Point,))

end
