# This file is a part of Julia. License is MIT: https://julialang.org/license
# A task without a stack size goes as deep as about the root task does, and overflowing it raises
# StackOverflowError, which the task can catch and go on from; the root task is usable after.

const DEPTH = Ref(0)
recurse(n) = (DEPTH[] = n; recurse(n + 1) + 1)
finite(n) = n == 0 ? 0 : finite(n - 1) + 1

function overflow_depth()
    DEPTH[] = 0
    try
        recurse(1)
        error("recursion returned")
    catch err
        err isa StackOverflowError || rethrow()
    end
    return DEPTH[]
end

run_task(f, size = 0) = fetch(schedule(size == 0 ? Task(f) : Task(f, size)))

root_depth = overflow_depth()
println("root: StackOverflowError at depth ", root_depth)

task_depth, after = run_task() do
    d = overflow_depth()
    return d, finite(d ÷ 2)
end
println("default task: StackOverflowError at depth ", task_depth, ", then finite(", task_depth ÷ 2, ") = ", after)
@assert 2 * task_depth >= root_depth
@assert after == task_depth ÷ 2

DEPTH[] = 0
try
    run_task(() -> recurse(1))
    error("recursion returned")
catch err
    @assert err isa TaskFailedException && err.task.result isa StackOverflowError
end
println("default task: uncaught StackOverflowError at depth ", DEPTH[], " fails the task")

sized_depth = run_task(overflow_depth, 1 << 20)
println("1 MiB task: StackOverflowError at depth ", sized_depth)

@assert run_task(() -> finite(300)) == 300
@assert finite(root_depth ÷ 2) == root_depth ÷ 2
again = overflow_depth()
println("root again: StackOverflowError at depth ", again)
@assert 10 * again >= 9 * root_depth
println("task recursion and overflow recovery ok")
