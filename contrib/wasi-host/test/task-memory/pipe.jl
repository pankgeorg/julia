# This file is a part of Julia. License is MIT: https://julialang.org/license

# pipe.jl [N [bytes]]: N writes of two bytes, or of one byte with `bytes` (write(::LibuvStream,
# ::UInt8) passes libuv a pointer to a Ref, which libuv reads only when the queued write runs).
function pipe_writes(n)
    p = Pipe()
    Base.link_pipe!(p, reader_supports_async=true, writer_supports_async=true)
    reader = @async read(p)
    @sync begin
        @async write(p, zeros(UInt16, 660_000))
        yield()
        order = UInt16(0)
        for _ = 1:n
            @async (order += UInt16(1); write(p, order); nothing)
        end
        println("queued ", n)
        flush(stdout)
        yield()
        @async close(p.in)
    end
    data = reinterpret(UInt16, fetch(reader))
    @assert length(data) == 660_000 + n
    @assert data[end-n:end] == UInt16.(0:n)
    println("pipe ok ", n)
end

function pipe_bytes(n)
    p = Pipe()
    Base.link_pipe!(p, reader_supports_async=true, writer_supports_async=true)
    reader = @async read(p)
    @sync begin
        @async write(p, zeros(UInt8, 1_320_000))
        yield()
        for k = 1:n
            @async (write(p, k % UInt8); nothing)
        end
        println("queued ", n, " bytes")
        flush(stdout)
        yield()
        @async close(p.in)
    end
    data = fetch(reader)
    @assert length(data) == 1_320_000 + n
    @assert data[end-n+1:end] == [k % UInt8 for k in 1:n]
    println("pipe bytes ok ", n)
end

n = isempty(ARGS) ? Int(typemax(UInt16)) : parse(Int, ARGS[1])
(length(ARGS) > 1 && ARGS[2] == "bytes" ? pipe_bytes : pipe_writes)(n)
