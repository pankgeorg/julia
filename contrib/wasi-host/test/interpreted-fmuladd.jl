# This file is a part of Julia. License is MIT: https://julialang.org/license

Sys.KERNEL === :WASI && Base.JLOptions().compile_enabled == Base.JL_OPTIONS_COMPILE_OFF ||
    error("Run this fixture on WASI with --compile=no")

using Test

for T in (Float32, Float64)
    op = "llvm.fmuladd.f$(8 * sizeof(T))"
    @eval madd(a::$T, b::$T, c::$T) = ccall($op, llvmcall, $T, ($T, $T, $T), a, b, c)
    for n in (2, 3, 4, 8, 16)
        V = NTuple{n, VecElement{T}}
        op = "llvm.fmuladd.v$(n)f$(8 * sizeof(T))"
        @eval madd(a::$V, b::$V, c::$V) = ccall($op, llvmcall, $V, ($V, $V, $V), a, b, c)
    end
end

const Pair32 = NTuple{2, VecElement{Float32}}
const Mixed = Tuple{VecElement{Float32}, VecElement{Int32}}
bad_width(x) = ccall("llvm.fmuladd.v4f32", llvmcall, Pair32, (Pair32, Pair32, Pair32), x, x, x)
bad_lane(x) = ccall("llvm.fmuladd.v2f32", llvmcall, Mixed, (Mixed, Mixed, Mixed), x, x, x)
bad_arity(x) = ccall("llvm.fmuladd.f32", llvmcall, Float32, (Float32, Float32), x, x)
bad_argument(x) = ccall("llvm.fmuladd.f32", llvmcall, Float32, (Float32, Float64, Float32), x, x, x)
other_op(x) = ccall("llvm.fma.f32", llvmcall, Float32, (Float32, Float32, Float32), x, x, x)

@testset "Interpreted floating-point multiply-add" begin
    for T in (Float32, Float64)
        @test madd(T(2), T(3), T(-1)) === T(5)
        @test madd(-zero(T), one(T), -zero(T)) === -zero(T)
        @test isnan(madd(zero(T), T(Inf), one(T)))
        for n in (2, 3, 4, 8, 16)
            a = ntuple(i -> VecElement(T(i)), n)
            b = ntuple(i -> VecElement(T(i - 4)), n)
            c = ntuple(i -> VecElement(T(2i)), n)
            @test madd(a, b, c) === ntuple(i -> VecElement(T(i * (i - 2))), n)
        end
    end
    err = "`llvmcall` requires the compiler"
    @test_throws err bad_width((VecElement(1f0), VecElement(2f0)))
    @test_throws err bad_lane((VecElement(1f0), VecElement(Int32(2))))
    @test_throws err bad_arity(1f0)
    @test_throws err bad_argument(1f0)
    @test_throws err other_op(1f0)
end
