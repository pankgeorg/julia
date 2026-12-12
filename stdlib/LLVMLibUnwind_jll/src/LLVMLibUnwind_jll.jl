# This file is a part of Julia. License is MIT: https://julialang.org/license

## dummy stub for https://github.com/JuliaBinaryWrappers/LLVMLibUnwind_jll.jl

baremodule LLVMLibUnwind_jll
using Base, Libdl

export llvmlibunwind

# These get calculated in __init__()
const PATH = Ref("")
const PATH_list = String[]
const LIBPATH = Ref("")
const LIBPATH_list = String[]
artifact_dir::String = ""

llvmlibunwind_path::String = ""
const llvmlibunwind = Sys.KERNEL === :WASI ? LazyLibrary("libunwind") : LazyLibrary(BundledLazyLibraryPath("libunwind"))

function eager_mode()
    dlopen(llvmlibunwind)
end
@static if Sys.KERNEL === :WASI
    is_available() = dlopen("libunwind"; throw_error=false) !== nothing
    availability_reason() = is_available() ? nothing : "libunwind is not linked into this WASI image"
else
    is_available() = @static Sys.isapple() ? true : false
end

# JLLWrappers path compatibility accessor
get_llvmlibunwind_path() = llvmlibunwind_path

function __init__()
    global llvmlibunwind_path = string(llvmlibunwind.path)
    Sys.KERNEL === :WASI && return nothing
    global artifact_dir = dirname(Sys.BINDIR)
    LIBPATH[] = dirname(llvmlibunwind_path)
    push!(LIBPATH_list, LIBPATH[])
end

if Base.generating_output()
    precompile(eager_mode, ())
    precompile(is_available, ())
end

end  # module LLVMLibUnwind_jll
