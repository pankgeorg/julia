# This file is a part of Julia. License is MIT: https://julialang.org/license

depth(n) = n == 0 ? 0 : 1 + depth(n - 1)

function overflows(n)
    try
        depth(n)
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

check_depth()
fetch(@async check_depth())
task = Task(() -> overflows(6000), 1024 * 1024)
@assert fetch(schedule(task))
println("stack checks passed")
