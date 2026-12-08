# This file is a part of Julia. License is MIT: https://julialang.org/license

const DEPTH = Ref(0)
recurse(n) = (DEPTH[] = n; recurse(n + 1) + 1)
finite(n) = n == 0 ? 0 : finite(n - 1) + 1

function check_overflow(stack_size)
    DEPTH[] = 0
    task = schedule(Task(() -> recurse(1), stack_size))
    try
        fetch(task)
        error("recursion returned")
    catch err
        @assert err isa TaskFailedException && err.task.result isa StackOverflowError
    end
    println("StackOverflowError at depth ", DEPTH[], " with requested stack ", stack_size)
    return DEPTH[]
end

default_depth = check_overflow(0)
large_depth = check_overflow(1 << 20)
@assert default_depth <= large_depth
@assert fetch(schedule(Task(() -> finite(40)))) == 40
@assert fetch(schedule(Task(() -> finite(300), 1 << 20))) == 300
println("task recursion and overflow recovery ok")
