# This file is a part of Julia. License is MIT: https://julialang.org/license

using Test
import Mmap

if isempty(ARGS)
    @testset "WASI file-backed Mmap" begin
        offset = typemax(Int32)
        @test Mmap.file_extent(Int32(2), offset) == UInt64(offset) + 2
        mktemp() do path, source
            first = Mmap.mmap(source, Vector{UInt8}, 2, offset)
            first .= 0x45
            @test filesize(path) == Int64(offset) + 2
            open(path, "r+") do alias
                for shared in (true, false)
                    @test_throws Base.IOError Mmap.mmap(alias, Vector{UInt8}, 3, offset; shared)
                    @test filesize(path) == Int64(offset) + 2
                end
            end
            Mmap.sync!(first)
            seek(source, offset)
            @test read(source, 2) == [0x45, 0x45]
            Mmap.munmap!(first)
        end
    end
else
    source = open("mmap-finalizer.bin", "w+")
    write(source, "abc")
    flush(source)
    retained = ccall(:uv_wasi_dup, Cint, (RawFD,), Base.fd(source))
    @test retained >= 0
    @test ccall(:close, Cint, (Cint,), retained) == 0
    mapped = Mmap.mmap(source, Vector{UInt8}, 2, 1)
    mapped[1] = 0x45
    @test ccall(:close, Cint, (Cint,), retained) == 0
    if only(ARGS) == "explicit"
        @test_throws SystemError Mmap.munmap!(mapped)
        close(source)
        @test read("mmap-finalizer.bin", String) == "abc"
    elseif only(ARGS) == "finalize"
        finalize(mapped.ref.mem)
        println("finalizer returned to caller")
    else
        @assert only(ARGS) == "exit"
        global live_at_exit = mapped
    end
end
