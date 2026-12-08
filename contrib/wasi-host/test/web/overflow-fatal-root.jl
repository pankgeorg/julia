# This file is a part of Julia. License is MIT: https://julialang.org/license
# Unbounded recursion in compiled code without stack checks, in the root: fatal.
say(x...) = (println(x...); flush(stdout))
function nest(N)
    e = :x
    for i in 1:N
        e = Expr(:call, :f, e)
    end
    e
end
e = nest(100_000)
say("root next")
copy(e)
say("not reached")
