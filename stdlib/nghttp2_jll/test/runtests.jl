# This file is a part of Julia. License is MIT: https://julialang.org/license

using Test, Libdl, nghttp2_jll

struct nghttp2_info
    age::Cint
    version_num::Cint
    version_str::Cstring
    proto_str::Cstring
end

@testset "nghttp2_jll" begin
    if Sys.KERNEL === :WASI
        @test !nghttp2_jll.is_available()
        @test dlopen(nghttp2_jll.libnghttp2; throw_error=false) === nothing
    else
        info = unsafe_load(ccall((:nghttp2_version,libnghttp2), Ptr{nghttp2_info}, (Cint,), 0))
        @test VersionNumber(unsafe_string(info.version_str)) == v"1.72.0"
    end

    # Preserve the JLLWrappers path compatibility accessor used by packages.
    @test nghttp2_jll.get_libnghttp2_path() == nghttp2_jll.libnghttp2_path
end
