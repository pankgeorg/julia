# This file is a part of Julia. License is MIT: https://julialang.org/license

module PCMid

using PCLeaf

# Set by __init__ in the process that loads the module, never saved in a cache file.
const INIT_COUNT = Ref(0)
const INIT_PID = Ref(0)

function __init__()
    INIT_COUNT[] += 1
    INIT_PID[] = getpid()
end

@generated function tuplesum(t::NTuple{N, Int}) where {N}
    ex = :(0)
    for i in 1:N
        ex = :($ex + t[$i])
    end
    return ex
end

total(n::Int) = PCLeaf.sumsq(n) + tuplesum((1, 2, 3))

# The extension adds a method for PCWeak's type.
weakhook(x) = "no extension"

precompile(total, (Int,))
precompile(tuplesum, (NTuple{3, Int},))

end
