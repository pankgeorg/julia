# This file is a part of Julia. License is MIT: https://julialang.org/license

using Test, Libdl, OpenBLAS_jll

if Base.USE_BLAS64
    macro blasfunc(x)
        return Expr(:quote, Symbol(x, "64_"))
    end
else
    macro blasfunc(x)
        return Expr(:quote, x)
    end
end

@testset "OpenBLAS_jll" begin
    # The static WASI build keeps the OpenBLAS control API unsuffixed.
    symbol = Sys.KERNEL === :WASI ? :openblas_set_num_threads : @blasfunc(openblas_set_num_threads)
    @test dlsym(OpenBLAS_jll.libopenblas, symbol; throw_error=false) !== nothing

    # Preserve the JLLWrappers path compatibility accessor used by packages.
    @test OpenBLAS_jll.get_libopenblas_path() == OpenBLAS_jll.libopenblas_path
end
