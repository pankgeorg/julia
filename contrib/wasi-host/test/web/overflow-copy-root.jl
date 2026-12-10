# This file is a part of Julia. License is MIT: https://julialang.org/license
# Unbounded recursion in compiled code (copy(::Expr)) in the root task: a StackOverflowError
# that the program catches, as on native Julia, after which the session continues.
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
try
    copy(e)
    error("deep copy returned")
catch err
    err isa StackOverflowError || rethrow()
end
@assert copy(nest(10)) == nest(10)
say("caught StackOverflowError and recovered")
