# This file is a part of Julia. License is MIT: https://julialang.org/license

using Test

@testset "SignalCondition as the only event source" begin
    s = Base.SignalCondition(Base.SIGWINCH)
    @test ccall(:raise, Cint, (Cint,), Base.SIGWINCH) == 0
    wait(s)
    close(s)
end

@testset "SignalCondition callback as the only event source" begin
    done = Channel{Nothing}(1)
    s = Base.SignalCondition(Base.SIGWINCH) do cond
        close(cond)
        put!(done, nothing)
    end
    @test ccall(:raise, Cint, (Cint,), Base.SIGWINCH) == 0
    take!(done)
    @test !isopen(s)
end
