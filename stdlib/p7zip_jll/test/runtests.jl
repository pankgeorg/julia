# This file is a part of Julia. License is MIT: https://julialang.org/license

using Test, Libdl, p7zip_jll

@testset "p7zip_jll" begin
    if Sys.KERNEL === :WASI
        @test !p7zip_jll.is_available()
        @test_throws "Executable 'p7zip' is not available on WASI" p7zip_jll.p7zip()
    else
        @test isfile(p7zip_jll.p7zip_path)
    end
end
