# This file is a part of Julia. License is MIT: https://julialang.org/license

case = first(ARGS)
if case == "script-args"
    @assert ARGS[2:end] == ["two words", "", "--flag"]
    println("script arguments passed")
elseif case == "task-channel"
    channel = Channel{Int}(0)
    task = @task (put!(channel, 41); 42)
    schedule(task)
    @assert take!(channel) == 41
    @assert fetch(task) == 42
    println("task and channel passed")
elseif case == "subprocess"
    @assert success(run(`true`))
    println("subprocess passed")
elseif case == "interrupt"
    Base.exit_on_sigint(false)
    function spin_until_interrupted()
        println("waiting in loop")
        flush(stdout)
        i = 0
        try
            while true
                i += 1
            end
        catch err
            err isa InterruptException || rethrow()
            println("caught InterruptException")
        end
    end
    spin_until_interrupted()
elseif case == "linear-algebra"
    using LinearAlgebra, Random
    Random.seed!(0)
    A = rand(50, 50)
    x = Float64.(1:50)
    F = lu(A)
    @assert isapprox(F \ (A * x), x; rtol=1e-10)
    println("50 by 50 LU solve passed")
elseif case == "offline-pkg"
    using Pkg
    @assert Pkg.OFFLINE_MODE[]
    Pkg.activate(pwd())
    Pkg.add(path=ARGS[2])
    using SmokePackage
    @assert SmokePackage.answer() == 42
    println("offline Pkg.add and import passed")
elseif case == "downloads"
    using Downloads
    mktempdir() do dir
        output = joinpath(dir, "download")
        @assert Downloads.download(ARGS[2] * "/body", output; timeout=10) == output
        @assert read(output, String) == repeat("loopback\n", 1024)
    end
    println("loopback HTTP download passed")
elseif case == "compiled-loop"
    include(joinpath(@__DIR__, "guest-jit-repl", "jitstats.jl"))
    using .JITStats: how, stats
    function smoke_sum(n)
        s = 0
        for i in 1:n
            s += i
        end
        return s
    end
    before = stats()
    @assert before !== nothing "the runtime compiler is required"
    @assert smoke_sum(1000) == 500500
    @assert how(smoke_sum, (Int,)) == :compiled
    @assert smoke_sum(1001) == 501501
    after = stats()
    @assert after.loop > before.loop
    @assert after.promoted_calls > before.promoted_calls
    println("compiled loop passed (", after.promoted_calls - before.promoted_calls, " promoted calls)")
else
    error("unknown smoke case ", case)
end
