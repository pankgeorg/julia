# This file is a part of Julia. License is MIT: https://julialang.org/license

using LinearAlgebra, Test
using LinearAlgebra: BlasInt, libblastrampoline
using LinearAlgebra.BLAS: @blasfunc

@testset "Empty LAPACK workspace" begin
    for (T, trd, gelqf) in ((Float32, :ssytrd_, :sgelqf_), (Float64, :dsytrd_, :dgelqf_),
                            (ComplexF32, :chetrd_, :cgelqf_), (ComplexF64, :zhetrd_, :zgelqf_))
        @eval @testset $(string(T)) begin
            A = zeros($T, 0, 0)
            d, e = $(real(T))[], $(real(T))[]
            tau = $T[]
            work = Vector{$T}(undef, 1)
            info = Ref{BlasInt}()
            for uplo in (:U, :L)
                for lwork in (-1, 1)
                    work[1] = NaN
                    ccall((@blasfunc($trd), libblastrampoline), Cvoid,
                          (Ref{UInt8}, Ref{BlasInt}, Ptr{$T}, Ref{BlasInt}, Ptr{$(real(T))},
                           Ptr{$(real(T))}, Ptr{$T}, Ptr{$T}, Ref{BlasInt}, Ref{BlasInt}, Clong),
                          uplo === :U ? 'U' : 'L', 0, A, 1, d, e, tau, work, lwork, info, 1)
                    @test info[] == 0
                    @test work[1] == 1
                end
                S = $T <: Real ? Symmetric(A, uplo) : Hermitian(A, uplo)
                @test size(Matrix(hessenberg(S).Q)) == (0, 0)
            end

            for (m, n) in ((0, 0), (0, 3), (3, 0))
                A = zeros($T, m, n)
                for lwork in (-1, 1)
                    work[1] = NaN
                    ccall((@blasfunc($gelqf), libblastrampoline), Cvoid,
                          (Ref{BlasInt}, Ref{BlasInt}, Ptr{$T}, Ref{BlasInt}, Ptr{$T},
                           Ptr{$T}, Ref{BlasInt}, Ref{BlasInt}),
                          m, n, A, max(1, m), tau, work, lwork, info)
                    @test info[] == 0
                    @test work[1] == 1
                end
                @test begin
                    F = lq(A)
                    (size(F.L), size(Matrix(F.Q))) == ((m, 0), (0, n))
                end
            end
        end
    end
end
