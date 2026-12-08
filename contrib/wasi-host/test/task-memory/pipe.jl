# This file is a part of Julia. License is MIT: https://julialang.org/license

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

pipe_writes(isempty(ARGS) ? Int(typemax(UInt16)) : parse(Int, only(ARGS)))
