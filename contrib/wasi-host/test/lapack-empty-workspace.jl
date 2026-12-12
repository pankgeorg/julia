# This file is a part of Julia. License is MIT: https://julialang.org/license

using LinearAlgebra, Test
using LinearAlgebra: BlasInt, libblastrampoline
using LinearAlgebra.BLAS: @blasfunc

function check_empty_workspace(call, work, info)
    work[1] = NaN
    call(-1)
    @test info[] == 0
    @test work[1] == 1
    queried = real(work[1])
    if info[] == 0 && isfinite(queried) && isinteger(queried) && queried >= 0
        resize!(work, max(1, Int(queried)))
        for lwork in (Int(queried), 1)
            work[1] = NaN
            call(lwork)
            @test info[] == 0
            @test work[1] == 1
        end
    end
end

function check_zero_reflectors(call, C, work, info, query, result)
    original = copy(C)
    resize!(work, 1)
    work[1] = NaN
    call(-1)
    @test info[] == 0
    @test work[1] == query
    @test C == original
    queried = real(work[1])
    if info[] == 0 && isinteger(queried) && 0 < queried <= 8192
        resize!(work, Int(queried))
        work[1] = NaN
        call(Int(queried))
        @test info[] == 0
        @test work[1] == result
        @test C == original
    end
end

@testset "Zero LAPACK reflectors" begin
    for (T, prefix) in ((Float32, :sorm), (Float64, :dorm),
                        (ComplexF32, :cunm), (ComplexF64, :zunm))
        for (suffix, wrapper) in ((:lq_, :ormlq!), (:qr_, :ormqr!),
                                  (:ql_, :ormql!), (:rq_, :ormrq!))
            symbol = Symbol(prefix, suffix)
            rowwise = suffix in (:lq_, :rq_)
            result = suffix in (:lq_, :qr_) ? 1 : 2176
            @eval @testset $(string(symbol)) begin
                work = zeros($T, 1)
                info = Ref{BlasInt}()
                tau = $T[]
                for (side, dims) in (('L', (2, 3)), ('R', (3, 2))),
                    trans in ('N', $T <: Real ? 'T' : 'C')
                    m, n = dims
                    A = $rowwise ? zeros($T, 0, 2) : zeros($T, 2, 0)
                    C = fill($T(2), m, n)
                    check_zero_reflectors(C, work, info, 2176, $result) do lwork
                        ccall((@blasfunc($symbol), libblastrampoline), Cvoid,
                              (Ref{UInt8}, Ref{UInt8}, Ref{BlasInt}, Ref{BlasInt}, Ref{BlasInt},
                               Ptr{$T}, Ref{BlasInt}, Ptr{$T}, Ptr{$T}, Ref{BlasInt},
                               Ptr{$T}, Ref{BlasInt}, Ref{BlasInt}, Clong, Clong),
                              side, trans, m, n, 0, A, max(1, stride(A, 2)), tau,
                              C, m, work, lwork, info, 1, 1)
                    end
                    @test LAPACK.$wrapper(side, trans, A, tau, C) === C
                    @test all(==(2), C)
                end
            end
        end

        hr, tr, br = (Symbol(prefix, suffix) for suffix in (:hr_, :tr_, :br_))
        @eval @testset $(string(T)) begin
            A = zeros($T, 1, 1)
            tau = $T[]
            work = zeros($T, 1)
            info = Ref{BlasInt}()
            for (side, dims) in (('L', (1, 3)), ('R', (3, 1))),
                trans in ('N', $T <: Real ? 'T' : 'C')
                m, n = dims
                C = fill($T(2), m, n)
                check_zero_reflectors(C, work, info, 96, 1) do lwork
                    ccall((@blasfunc($hr), libblastrampoline), Cvoid,
                          (Ref{UInt8}, Ref{UInt8}, Ref{BlasInt}, Ref{BlasInt}, Ref{BlasInt},
                           Ref{BlasInt}, Ptr{$T}, Ref{BlasInt}, Ptr{$T}, Ptr{$T}, Ref{BlasInt},
                           Ptr{$T}, Ref{BlasInt}, Ref{BlasInt}, Clong, Clong),
                          side, trans, m, n, 1, 1, A, 1, tau, C, m, work, lwork, info, 1, 1)
                end
                @test LAPACK.ormhr!(side, trans, 1, 1, A, tau, C) === C
                @test all(==(2), C)
                for uplo in ('U', 'L')
                    check_zero_reflectors(C, work, info, 96, 1) do lwork
                        ccall((@blasfunc($tr), libblastrampoline), Cvoid,
                              (Ref{UInt8}, Ref{UInt8}, Ref{UInt8}, Ref{BlasInt}, Ref{BlasInt},
                               Ptr{$T}, Ref{BlasInt}, Ptr{$T}, Ptr{$T}, Ref{BlasInt},
                               Ptr{$T}, Ref{BlasInt}, Ref{BlasInt}, Clong, Clong, Clong),
                              side, uplo, trans, m, n, A, 1, tau, C, m, work, lwork, info, 1, 1, 1)
                    end
                    @test LAPACK.ormtr!(side, uplo, trans, A, tau, C) === C
                    @test all(==(2), C)
                end
                for vect in ('Q', 'P')
                    check_zero_reflectors(C, work, info, 96, 96) do lwork
                        ccall((@blasfunc($br), libblastrampoline), Cvoid,
                              (Ref{UInt8}, Ref{UInt8}, Ref{UInt8}, Ref{BlasInt}, Ref{BlasInt},
                               Ref{BlasInt}, Ptr{$T}, Ref{BlasInt}, Ptr{$T}, Ptr{$T}, Ref{BlasInt},
                               Ptr{$T}, Ref{BlasInt}, Ref{BlasInt}, Clong, Clong, Clong),
                              vect, side, trans, m, n, 0, A, 1, tau, C, m, work, lwork, info, 1, 1, 1)
                    end
                end
            end
        end
    end
end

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

    @testset "Factorizations" begin
        for (T, prefix) in ((Float32, :s), (Float64, :d), (ComplexF32, :c), (ComplexF64, :z))
            for routine in (:geqlf, :geqrf, :gerqf)
                symbol = Symbol(prefix, routine, :_)
                wrapper = Symbol(routine, :!)
                @eval @testset $(string(symbol)) begin
                    for (m, n) in ((0, 0), (0, 3), (3, 0))
                        A = zeros($T, m, n)
                        tau = $T[]
                        work = Vector{$T}(undef, 1)
                        info = Ref{BlasInt}()
                        check_empty_workspace(work, info) do lwork
                            ccall((@blasfunc($symbol), libblastrampoline), Cvoid,
                                  (Ref{BlasInt}, Ref{BlasInt}, Ptr{$T}, Ref{BlasInt},
                                   Ptr{$T}, Ptr{$T}, Ref{BlasInt}, Ref{BlasInt}),
                                  m, n, A, max(1, m), tau, work, lwork, info)
                        end
                        @test LAPACK.$wrapper(A, tau) == (A, tau)
                    end
                end
            end

            gebrd = Symbol(prefix, :gebrd_)
            getri = Symbol(prefix, :getri_)
            gehrd = Symbol(prefix, :gehrd_)
            @eval @testset $(string(T)) begin
                work = Vector{$T}(undef, 1)
                info = Ref{BlasInt}()
                d, e = $(real(T))[], $(real(T))[]
                tauq, taup = $T[], $T[]
                for (m, n) in ((0, 0), (0, 3), (3, 0))
                    A = zeros($T, m, n)
                    check_empty_workspace(work, info) do lwork
                        ccall((@blasfunc($gebrd), libblastrampoline), Cvoid,
                              (Ref{BlasInt}, Ref{BlasInt}, Ptr{$T}, Ref{BlasInt},
                               Ptr{$(real(T))}, Ptr{$(real(T))}, Ptr{$T}, Ptr{$T},
                               Ptr{$T}, Ref{BlasInt}, Ref{BlasInt}),
                              m, n, A, max(1, m), d, e, tauq, taup, work, lwork, info)
                    end
                    @test LAPACK.gebrd!(A) == (A, d, e, tauq, taup)
                end

                A = zeros($T, 0, 0)
                ipiv = BlasInt[]
                check_empty_workspace(work, info) do lwork
                    ccall((@blasfunc($getri), libblastrampoline), Cvoid,
                          (Ref{BlasInt}, Ptr{$T}, Ref{BlasInt}, Ptr{BlasInt},
                           Ptr{$T}, Ref{BlasInt}, Ref{BlasInt}),
                          0, A, 1, ipiv, work, lwork, info)
                end
                @test LAPACK.getri!(A, ipiv) == A
                @test inv(lu(A)) == A

                check_empty_workspace(work, info) do lwork
                    ccall((@blasfunc($gehrd), libblastrampoline), Cvoid,
                          (Ref{BlasInt}, Ref{BlasInt}, Ref{BlasInt}, Ptr{$T}, Ref{BlasInt},
                           Ptr{$T}, Ptr{$T}, Ref{BlasInt}, Ref{BlasInt}),
                          0, 1, 0, A, 1, tauq, work, lwork, info)
                end
                @test LAPACK.gehrd!(A) == (A, tauq)
            end

            for routine in (T <: Real ? (:sytrf,) : (:sytrf, :hetrf))
                symbol = Symbol(prefix, routine, :_)
                structure = routine === :sytrf ? Symmetric : Hermitian
                @eval @testset $(string(symbol)) begin
                    A = zeros($T, 0, 0)
                    ipiv = BlasInt[]
                    work = Vector{$T}(undef, 1)
                    info = Ref{BlasInt}()
                    for (uplo, triangle) in (('U', :U), ('L', :L))
                        check_empty_workspace(work, info) do lwork
                            ccall((@blasfunc($symbol), libblastrampoline), Cvoid,
                                  (Ref{UInt8}, Ref{BlasInt}, Ptr{$T}, Ref{BlasInt}, Ptr{BlasInt},
                                   Ptr{$T}, Ref{BlasInt}, Ref{BlasInt}, Clong),
                                  uplo, 0, A, 1, ipiv, work, lwork, info, 1)
                        end
                        @test size(bunchkaufman($structure(A, triangle))) == (0, 0)
                    end
                end
            end
        end
    end

    @testset "Eigenproblems" begin
        for T in (Float32, Float64, ComplexF32, ComplexF64)
            @testset "$T" begin
                A = view(zeros(T, 1, 1), 1:0, 1:0)
                VL, VR = copy(parent(A)), copy(parent(A))
                left, right = LAPACK.trevc!('B', 'A', BlasInt[], A,
                                           view(VL, 1:0, 1:0), view(VR, 1:0, 1:0))
                @test size(left) == size(right) == (0, 0)
                @test all(isempty, LAPACK.gges3!('V', 'V', A, copy(A)))
                @test all(isempty, LAPACK.ggev3!('N', 'N', A, copy(A)))

                for (side, dims) in (('L', (0, 3)), ('R', (3, 0)))
                    C = zeros(T, dims)
                    @test LAPACK.ormlq!(side, 'N', A, T[], C) === C
                    @test LAPACK.ormqr!(side, 'N', A, T[], C) === C
                end
            end
        end

        for (T, stegr) in ((Float32, :sstegr_), (Float64, :dstegr_))
            @eval @testset $(string(stegr)) begin
                d, e, w, z = zeros($T, 1), zeros($T, 1), zeros($T, 1), zeros($T, 1)
                isuppz = zeros(BlasInt, 2)
                work, iwork = zeros($T, 1), zeros(BlasInt, 1)
                m = Ref{BlasInt}()
                info = Ref{BlasInt}()
                for lwork in (-1, 0, 1)
                    work[1] = NaN
                    iwork[1] = -1
                    ccall((@blasfunc($stegr), libblastrampoline), Cvoid,
                          (Ref{UInt8}, Ref{UInt8}, Ref{BlasInt}, Ptr{$T}, Ptr{$T},
                           Ref{$T}, Ref{$T}, Ref{BlasInt}, Ref{BlasInt}, Ref{$T}, Ref{BlasInt},
                           Ptr{$T}, Ptr{$T}, Ref{BlasInt}, Ptr{BlasInt}, Ptr{$T},
                           Ref{BlasInt}, Ptr{BlasInt}, Ref{BlasInt}, Ref{BlasInt}, Clong, Clong),
                          'V', 'V', 0, d, e, -1, 1, 0, 0, 0, m, w, z, 1, isuppz,
                          work, lwork, iwork, lwork, info, 1, 1)
                    @test info[] == 0
                    @test work[1] == iwork[1] == 0
                    if lwork != -1
                        @test m[] == 0
                    end
                end
            end
        end
    end
end
