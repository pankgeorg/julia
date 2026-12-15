# This file is a part of Julia. License is MIT: https://julialang.org/license

## dummy stub for https://github.com/JuliaBinaryWrappers/PCRE2_jll.jl
baremodule PCRE2_jll
using Base, Libdl

export libpcre2_8

# These get calculated in __init__()
const PATH = Ref("")
const PATH_list = String[]
const LIBPATH = Ref("")
const LIBPATH_list = String[]
artifact_dir::String = ""

libpcre2_8_path::String = ""
# Base's library, so that Julia has one object for this file
const libpcre2_8 = Base.PCRE.PCRE_LIB

function eager_mode()
    dlopen(libpcre2_8)
end
@static if Sys.KERNEL === :WASI
    is_available() = dlopen("libpcre2-8"; throw_error=false) !== nothing
    availability_reason() = is_available() ? nothing : "libpcre2-8 is not linked into this WASI image"
else
    is_available() = true
end

# JLLWrappers path compatibility accessor
get_libpcre2_8_path() = libpcre2_8_path

function __init__()
    global libpcre2_8_path = string(libpcre2_8.path)
    Sys.KERNEL === :WASI && return nothing
    global artifact_dir = dirname(Sys.BINDIR)
    LIBPATH[] = dirname(libpcre2_8_path)
    push!(LIBPATH_list, LIBPATH[])
end

if Base.generating_output()
    precompile(eager_mode, ())
    precompile(is_available, ())
end

end  # module PCRE2_jll
