# This file is a part of Julia. License is MIT: https://julialang.org/license

## dummy stub for https://github.com/JuliaBinaryWrappers/LibUV_jll.jl

baremodule LibUV_jll
using Base, Libdl

if Sys.KERNEL === :WASI
    export libuv
    const libuv = LazyLibrary("libuv")
    get_libuv_path() = libuv.path
    eager_mode() = dlopen(libuv)
end
@static if Sys.KERNEL === :WASI
    is_available() = dlopen("libuv"; throw_error=false) !== nothing
    availability_reason() = is_available() ? nothing : "libuv is not linked into this WASI image"
else
    is_available() = true
end

end  # module LibUV_jll
