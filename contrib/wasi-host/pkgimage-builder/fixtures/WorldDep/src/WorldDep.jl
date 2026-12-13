# This file is a part of Julia. License is MIT: https://julialang.org/license

module WorldDep

const initializations = Ref(0)
__init__() = (initializations[] += 1)

@noinline function work(x::Int)
    x == -1 && error("through saved caller")
    x == -2 && return work(x) + 1
    x == -3 && wait(resume)
    return x + 11
end
const resume = Base.Event()

end
