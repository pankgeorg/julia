# This file is a part of Julia. License is MIT: https://julialang.org/license

## dummy stub for https://github.com/JuliaBinaryWrappers/LibUV_jll.jl

baremodule LibUV_jll
using Base, Libdl

# NOTE: This file is currently empty, as we link libuv statically for now.
if Sys.KERNEL === :WASI
    export libuv
    const libuv = LazyLibrary("libuv")
    get_libuv_path() = libuv.path
    eager_mode() = dlopen(libuv)
end
is_available() = true

end  # module LibUV_jll
