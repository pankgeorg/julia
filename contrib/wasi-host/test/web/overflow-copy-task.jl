# This file is a part of Julia. License is MIT: https://julialang.org/license
# Unbounded recursion in compiled code (copy(::Expr)) in a task: the task fails with a
# StackOverflowError, as on native Julia, and the session continues.
say(x...) = (println(x...); flush(stdout))
function nest(N)
    e = :x
    for i in 1:N
        e = Expr(:call, :f, e)
    end
    e
end
e = nest(100_000)
say("before: ", copy(nest(100)) == nest(100))
t = @async copy(e)
try
    wait(t)
    error("deep copy returned")
catch err
    err isa TaskFailedException || rethrow()
    only(Base.current_exceptions(t)).exception isa StackOverflowError || rethrow()
end
@assert fetch(@async copy(nest(10))) == nest(10)
say("caught StackOverflowError and recovered")
