# This file is a part of Julia. License is MIT: https://julialang.org/license

## dummy stub for https://github.com/JuliaBinaryWrappers/OpenSSL_jll.jl

baremodule OpenSSL_jll
using Base, Libdl, Base.BinaryPlatforms

export libcrypto, libssl

# These get calculated in __init__()
const PATH = Ref("")
const PATH_list = String[]
const LIBPATH = Ref("")
const LIBPATH_list = String[]
artifact_dir::String = ""

libcrypto_path::String = ""
const libcrypto = Sys.KERNEL === :WASI ? LazyLibrary("libcrypto") : LazyLibrary(
    if Sys.iswindows()
        if arch(HostPlatform()) == "x86_64"
            BundledLazyLibraryPath("libcrypto-3-x64.dll")
        else
            BundledLazyLibraryPath("libcrypto-3.dll")
        end
    elseif Sys.isapple()
        BundledLazyLibraryPath("libcrypto.3.dylib")
    elseif Sys.islinux() || Sys.isfreebsd()
        BundledLazyLibraryPath("libcrypto.so.3")
    else
        error("OpenSSL_jll: Library 'libcrypto' is not available for $(Sys.KERNEL)")
    end
)

libssl_path::String = ""
const libssl = Sys.KERNEL === :WASI ? LazyLibrary("libssl") : LazyLibrary(
    if Sys.iswindows()
        if arch(HostPlatform()) == "x86_64"
            BundledLazyLibraryPath("libssl-3-x64.dll")
        else
            BundledLazyLibraryPath("libssl-3.dll")
        end
    elseif Sys.isapple()
        BundledLazyLibraryPath("libssl.3.dylib")
    elseif Sys.islinux() || Sys.isfreebsd()
        BundledLazyLibraryPath("libssl.so.3")
    else
        error("OpenSSL_jll: Library 'libssl' is not available for $(Sys.KERNEL)")
    end;
    dependencies = LazyLibrary[libcrypto]
)

function eager_mode()
    dlopen(libcrypto)
    dlopen(libssl)
end
@static if Sys.KERNEL === :WASI
    function availability_reason()
        for product in ("libssl", "libcrypto")
            dlopen(product; throw_error=false) === nothing && return "$product is not linked into this WASI image"
        end
        return nothing
    end
    is_available() = availability_reason() === nothing
else
    is_available() = true
end

# JLLWrappers path compatibility accessors
get_libcrypto_path() = libcrypto_path
get_libssl_path() = libssl_path

function __init__()
    global libcrypto_path = string(libcrypto.path)
    global libssl_path = string(libssl.path)
    Sys.KERNEL === :WASI && return nothing
    global artifact_dir = dirname(Sys.BINDIR)
    LIBPATH[] = dirname(libssl_path)
    push!(LIBPATH_list, LIBPATH[])
end

if Base.generating_output()
    precompile(eager_mode, ())
    precompile(is_available, ())
end

end  # module OpenSSL_jll
