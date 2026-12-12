# This file is a part of Julia. License is MIT: https://julialang.org/license

using Test, Libdl, LinearAlgebra, SparseArrays, OpenBLAS_jll, SuiteSparse_jll
using LinearAlgebra.BLAS: @blasfunc

@testset "Direct LAPACK lookup" begin
    handle = dlopen(OpenBLAS_jll.libopenblas)
    for name in (@blasfunc(sgetrf_), @blasfunc(dgetrf_), @blasfunc(cgetrf_), @blasfunc(zgetrf_),
                 @blasfunc(sgetrs_), @blasfunc(dgetrs_), @blasfunc(cgetrs_), @blasfunc(zgetrs_))
        @test dlsym(handle, name) != C_NULL
    end
end

@testset "Static sparse libraries" begin
    @test SuiteSparse_jll.is_available()
    @test dlsym(dlopen(SuiteSparse_jll.libklu), Int === Int64 ? :klu_l_defaults : :klu_defaults) != C_NULL
    @test dlsym(dlopen(SuiteSparse_jll.libcolamd), Int === Int64 ? :colamd_l : :colamd) != C_NULL
    if Base.USE_GPL_LIBS
        @test SparseArrays.UMFPACK.UmfpackLU(spzeros(0, 0)) isa Factorization
        for T in (Float64, ComplexF64)
            A = sparse(reshape(T[2], 1, 1))
            @test qr(A) \ T[4] ≈ T[2]
            @test cholesky(A) \ T[4] ≈ T[2]
        end
    end
end
