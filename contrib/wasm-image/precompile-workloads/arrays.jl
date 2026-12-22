# This file is a part of Julia. License is MIT: https://julialang.org/license

using LinearAlgebra, Random, SparseArrays

# Dynamic calls leave a trace at the boundary that an interpreted caller uses.
call(f, args...; kwargs...) = invokelatest(f, args...; kwargs...)

function dense(rng, ::Type{T}) where T
    n = 12
    A = T === Int ? rand(rng, 1:9, n, n) + 32I : rand(rng, T, n, n) + T(32) * I
    B = reverse(A; dims = 1)
    C = similar(A)
    x = A[:, 1]
    spd = T <: Real ? Symmetric(A + A') : Hermitian(A + A')
    tri = UpperTriangular(A)
    call(lu, A)
    call(lu, A; check = false)
    call(qr, A)
    call(cholesky, spd)
    call(eigen, A)
    call(eigen, spd)
    call(svd, A)
    call(\, A, x)
    call(\, tri, x)
    call(*, tri, x)
    call(*, spd, x)
    call(det, A)
    call(inv, A)
    call(norm, A)
    call(dot, A, B)
    call(dot, x, x)
    call(mul!, C, A, B)
    call(*, A, B)
    call(*, A, x)
    call(adjoint, A)
    call(copy, A')
    call(LAPACK.chkfinite, A)
    if T <: BLAS.BlasFloat
        call(LAPACK.getrf!, copy(A))
        call(LAPACK.getrf!, copy(A), Vector{BLAS.BlasInt}(undef, n); check = false)
        call(BLAS.gemm!, 'N', 'N', one(T), A, B, zero(T), C)
    end
    return nothing
end

square(x) = x * x + 1

function arrays(rng, ::Type{T}) where T
    n = 12
    x = T === Int ? rand(rng, -99:99, n^2) : rand(rng, T, n^2)
    y = reverse(x)
    z = similar(x)
    A = reshape(x, n, n)
    B = reshape(y, n, n)
    indices = 1:2:n
    av = view(A, indices, :)
    call(sum, x)
    call(maximum, T <: Real ? x : abs.(x))
    call(sort, T <: Real ? x : abs.(x))
    call(map, abs, x)
    call(map, square, x)
    for (f, args) in ((+, (x, y)), (*, (x, y)), (sin, (x,)))
        call(Base.Broadcast.materialize, Base.Broadcast.broadcasted(f, args...))
    end
    if T <: Real
        predicate = >(T(1))
        call(Base.Broadcast.materialize, Base.Broadcast.broadcasted(>, x, T(1)))
        call(findall, predicate, x)
    end
    bc = Base.Broadcast.broadcasted
    call(Base.Broadcast.materialize!, z, bc(+, x, bc(*, one(T), y)))
    call(cumsum, x)
    call(reshape, x, 6, 24)
    call(permutedims, A)
    call(hcat, A, B)
    call(vcat, A, B)
    call(getindex, A, indices, :)
    call(view, A, indices, :)
    call(sum, av)
    call(copyto!, z, x)
    call(fill!, z, one(T))
    return nothing
end

function sparse_arrays(::Type{T}) where T
    rows = [1, 2, 3, 1, 2]
    cols = [1, 2, 3, 2, 3]
    A = call(sparse, rows, cols, T[6, 6, 6, -1, -1], 3, 3)
    x = ones(T, 3)
    call(*, A, x)
    call(\, A, x)
    call(lu, A)
    return nothing
end

rng = Xoshiro(12345)
for T in (Float64, Float32, ComplexF64, Int)
    dense(rng, T)
    arrays(rng, T)
    sparse_arrays(T)
end
Random.seed!(12345)
for T in (Float64, Float32, ComplexF64)
    call(rand, T, 144)
    call(randn, T, 144)
    call(rand!, Vector{T}(undef, 144))
    call(randn!, Vector{T}(undef, 144))
end
call(rand, Int, 144)
