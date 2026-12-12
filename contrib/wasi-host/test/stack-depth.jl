# This file is a part of Julia. License is MIT: https://julialang.org/license

depth(n) = n == 0 ? 0 : 1 + depth(n - 1)

function overflows(n)
    try
        # Stack overflow is outside the inferred effects, so keep this handler reachable.
        Base.inferencebarrier(depth)(n)
        return false
    catch err
        err isa StackOverflowError || rethrow()
        return true
    end
end

function check_depth()
    @assert depth(6000) == 6000
    @assert overflows(100_000)
    @assert depth(6000) == 6000
    source = "(" ^ 320 * "x" * ")" ^ 320
    @assert Base.JuliaSyntax.parsestmt(Expr, source) === :x
end

if ARGS == ["overflow"]
    @assert overflows(100_000)
    @assert depth(128) == 128
    println("StackOverflowError caught and recovered")
else
    check_depth()
    fetch(@async check_depth())
    task = Task(1024 * 1024) do
        @assert overflows(6000)
        depth(128) == 128
    end
    @assert fetch(schedule(task))
    println("stack checks passed")
end
