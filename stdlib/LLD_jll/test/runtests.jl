# This file is a part of Julia. License is MIT: https://julialang.org/license

using Test, Libdl, LLD_jll

@testset "LLD_jll" begin
    if Sys.KERNEL === :WASI
        @test !LLD_jll.is_available()
        @test_throws "Executable 'lld' is not available on WASI" LLD_jll.lld()
    else
        @test isfile(LLD_jll.lld_path)
        flavor = Sys.isapple() ? "darwin" : (Sys.iswindows() ? "link" : "gnu")
        @test success(`$(LLD_jll.lld()) -flavor $flavor --version`)
    end
end
