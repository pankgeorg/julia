# This file is a part of Julia. License is MIT: https://julialang.org/license

## dummy stub for https://github.com/JuliaBinaryWrappers/GMP_jll.jl
baremodule GMP_jll
using Base, Libdl
if Sys.KERNEL !== :WASI && !Sys.isapple()
    using CompilerSupportLibraries_jll
end

export libgmp, libgmpxx

# These get calculated in __init__()
const PATH = Ref("")
const PATH_list = String[]
const LIBPATH = Ref("")
const LIBPATH_list = String[]
artifact_dir::String = ""

libgmp_path::String = ""
const libgmp = LazyLibrary(
    if Sys.KERNEL === :WASI
        "libgmp"
    elseif Sys.iswindows()
        BundledLazyLibraryPath("libgmp-10.dll")
    elseif Sys.isapple()
        BundledLazyLibraryPath("libgmp.10.dylib")
    else
        BundledLazyLibraryPath("libgmp.so.10")
    end
)

libgmpxx_path::String = ""
const libgmpxx = LazyLibrary(
    if Sys.KERNEL === :WASI
        "libgmpxx"
    elseif Sys.iswindows()
        BundledLazyLibraryPath("libgmpxx-4.dll")
    elseif Sys.isapple()
        BundledLazyLibraryPath("libgmpxx.4.dylib")
    else
        BundledLazyLibraryPath("libgmpxx.so.4")
    end,
    dependencies = if Sys.KERNEL === :WASI
        LazyLibrary[]
    elseif Sys.isfreebsd()
        LazyLibrary[libgmp, libgcc_s]
    elseif Sys.isapple()
        LazyLibrary[libgmp]
    else
        LazyLibrary[libgmp, libstdcxx, libgcc_s]
    end
)

function eager_mode()
    @static if @isdefined CompilerSupportLibraries_jll
        CompilerSupportLibraries_jll.eager_mode()
    end
    dlopen(libgmp)
    Sys.KERNEL !== :WASI && dlopen(libgmpxx)
end
@static if Sys.KERNEL === :WASI
    is_available() = is_available("libgmp")
    is_available(product::AbstractString) = availability_reason(product) === nothing
    function availability_reason(product::AbstractString="libgmp")
        product in ("libgmp", "libgmpxx") || throw(ArgumentError("Unknown GMP product: $product"))
        return dlopen(product; throw_error=false) === nothing ? "$product is not linked into this WASI image" : nothing
    end
else
    is_available() = true
end

# JLLWrappers path compatibility accessors
get_libgmp_path() = libgmp_path
get_libgmpxx_path() = libgmpxx_path

function __init__()
    global libgmp_path = string(libgmp.path)
    global libgmpxx_path = string(libgmpxx.path)
    Sys.KERNEL === :WASI && return nothing
    global artifact_dir = dirname(Sys.BINDIR)
    LIBPATH[] = dirname(libgmp_path)
    push!(LIBPATH_list, LIBPATH[])
end

if Base.generating_output()
    precompile(eager_mode, ())
    precompile(is_available, ())
end

end  # module GMP_jll
