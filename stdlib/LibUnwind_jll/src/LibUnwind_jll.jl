# This file is a part of Julia. License is MIT: https://julialang.org/license

## dummy stub for https://github.com/JuliaBinaryWrappers/LibUnwind_jll.jl

baremodule LibUnwind_jll
using Base, Libdl
if Sys.KERNEL !== :WASI
    using Zlib_jll
    if !Sys.isfreebsd()
        using CompilerSupportLibraries_jll
    end
end

export libunwind

# These get calculated in __init__()
const PATH = Ref("")
const PATH_list = String[]
const LIBPATH = Ref("")
const LIBPATH_list = String[]
artifact_dir::String = ""

libunwind_path::String = ""
const libunwind = Sys.KERNEL === :WASI ? LazyLibrary("libunwind") : LazyLibrary(
    BundledLazyLibraryPath("libunwind.so.8"),
    dependencies = LazyLibrary[libz]
)

function eager_mode()
    Sys.KERNEL === :WASI && return dlopen(libunwind)
    @static if @isdefined CompilerSupportLibraries_jll
        CompilerSupportLibraries_jll.eager_mode()
    end
    Zlib_jll.eager_mode()
    dlopen(libunwind)
end
@static if Sys.KERNEL === :WASI
    is_available() = dlopen("libunwind"; throw_error=false) !== nothing
    availability_reason() = is_available() ? nothing : "libunwind is not linked into this WASI image"
else
    is_available() = @static(Sys.islinux() || Sys.isfreebsd()) ? true : false
end

# JLLWrappers path compatibility accessor
get_libunwind_path() = libunwind_path

function __init__()
    global libunwind_path = string(libunwind.path)
    Sys.KERNEL === :WASI && return nothing
    global artifact_dir = dirname(Sys.BINDIR)
    LIBPATH[] = dirname(libunwind_path)
    push!(LIBPATH_list, LIBPATH[])
end

if Base.generating_output()
    precompile(eager_mode, ())
    precompile(is_available, ())
end

end  # module LibUnwind_jll
