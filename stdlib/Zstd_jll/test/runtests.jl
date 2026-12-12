# This file is a part of Julia. License is MIT: https://julialang.org/license

using Test, Zstd_jll

@testset "Zstd_jll" begin
    let version = ccall((:ZSTD_versionNumber, libzstd), Cuint, ())
        @test 1_00_00 <= version < 2_00_00
    end
    if Sys.KERNEL === :WASI
        @test Zstd_jll.is_available()
        @test_throws "Executable 'zstd' is not available on WASI" zstd()
    else
        version = read(`$(zstd()) --version`, String)
        @test contains(version, "Zstandard CLI")
    end
end
