# This file is a part of Julia. License is MIT: https://julialang.org/license
# Unbounded recursion in compiled code without stack checks (the scaffold's copy(::Expr)):
# the engine's stack runs out inside a task, which ends the instance with a diagnosis.
say(x...) = (println(x...); flush(stdout))  # the fatal exit runs no atexit flush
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
catch err
    say("not reached: ", typeof(err))
end
say("not reached")
