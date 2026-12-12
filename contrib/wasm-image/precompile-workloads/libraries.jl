# This file is a part of Julia. License is MIT: https://julialang.org/license

using Base64, Dates, Downloads, Logging, Markdown, Printf, Random, SHA, Serialization,
    Sockets, Statistics, TOML, Tar, UUIDs, Unicode, LinearAlgebra

call(f, args...; kwargs...) = invokelatest(f, args...; kwargs...)

function text_and_display()
    words = ["alpha", "bravo", "charlie", "delta"]
    joined = call(join, words, ',')
    call(split, joined, ',')
    call(replace, joined, "bravo" => "B")
    call(replace, joined, r"[aeiou]" => "*")
    call(match, r"(\w+),(\w+)", joined)
    collect(call(eachmatch, r"\w+", joined))
    call(occursin, r"alpha", joined)
    call(parse, Int, "123456789")
    call(map, Base.Fix1(parse, Int), fill("123456789", 8))
    call(string, "value=", 123456789)
    call(Unicode.normalize, "cafe\u0301", :NFC)
    collect(call(Unicode.graphemes, "cafe\u0301"))

    dictionary = Dict{Int,Int}()
    members = Set{Int}()
    for i in 1:8
        call(setindex!, dictionary, 2i, i)
        call(push!, members, i)
    end
    call(map, Base.Fix1(getindex, dictionary), collect(1:8))
    call(map, in(members), collect(1:8))
    call(get, Dict("alpha" => 1), "alpha", 0)
    call(merge, Dict("alpha" => 1), Dict("bravo" => 2))
    call(union, members, Set(4:12))
    call(sort, words; rev = true)

    matrix = reshape(collect(1.0:12.0), 3, 4)
    call(print, IOBuffer(), matrix)
    for value in (nothing, missing, true, :alpha, 1, 1.25, 1.25f0, 3 + 2im, "alpha\nbeta",
            1:8, 1:2:8, range(0.0, 1.0; length = 9), (1, "alpha"), (value = 1, label = "alpha"),
            ["alpha", "beta"], matrix, matrix', Dict("alpha" => 1), members, r"\w+", Date(2024, 1, 2))
        call(show, IOBuffer(), value)
        call(show, IOContext(IOBuffer(), :limit => true), MIME"text/plain"(), value)
        call(repr, value)
    end
    for T in (Float64, Float32, ComplexF64, Int)
        values = T[3, 2, 7, 5]
        call(mean, values)
        call(var, values)
        call(std, values)
        T <: Real && call(median, values)
    end
end

function format_and_io(root)
    source = "name = \"example\"\n[table]\nvalues = [1, 2, 3]\n"
    data = call(TOML.parse, source)
    call(TOML.print, IOBuffer(), data; sorted = true)
    path = joinpath(root, "sample.toml")
    call(write, path, source)
    @assert call(read, path, String) == source
    @assert call(TOML.parsefile, path) == data
    open(path) do io
        call(readline, io)
        call(SHA.sha256, io)
    end
    call(SHA.sha1, codeunits(source))
    call(SHA.sha256, codeunits(source))
    encoded = call(base64encode, source)
    @assert String(call(base64decode, encoded)) == source
    io = IOBuffer()
    value = (values = [1, 2, 3], name = "sample")
    call(serialize, io, value)
    seekstart(io)
    @assert call(deserialize, io) == value

    date = call(Date, "2024-01-02", dateformat"yyyy-mm-dd")
    call(Dates.format, date + Day(3), dateformat"dd u yyyy")
    call(DateTime, "2024-01-02T03:04:05")
    call(Printf.format, Printf.Format("%s: %0.3f (%d)"), "sample", 1.25, 12)
    call(UUID, "261dd81b-dd7c-455a-afce-bd7786a67943")
    call(uuid4, Xoshiro(12345))
    md = call(Markdown.parse, "# Heading\n\n- **bold** and `code`\n- [link](https://example.invalid)\n")
    call(show, IOBuffer(), MIME"text/plain"(), md)
    call(show, IOBuffer(), MIME"text/html"(), md)
    with_logger(ConsoleLogger(IOBuffer())) do
        @info "sample" count = 3
        @warn "sample" path = "sample.toml"
    end
end

function archives(root)
    tree = mkpath(joinpath(root, "tree"))
    write(joinpath(mkpath(joinpath(tree, "dir")), "input"), "sample\n")
    symlink("dir/input", joinpath(tree, "link"))
    archive = joinpath(root, "sample.tar")
    call(Tar.create, tree, archive)
    headers = call(Tar.list, archive)
    @assert any(h -> h.type == :symlink, headers)
    extracted = call(Tar.extract, archive, joinpath(root, "extracted"))
    @assert readlink(joinpath(extracted, "link")) == "dir/input"
    @assert read(joinpath(extracted, "link"), String) == "sample\n"
    call(Tar.tree_hash, archive)
end

function download(root)
    server = listen(ip"127.0.0.1", 0)
    port = getsockname(server)[2]
    responder = @async begin
        for _ in 1:2
            socket = accept(server)
            try
                while !isempty(readline(socket))
                end
                write(socket, "HTTP/1.1 200 OK\r\nContent-Length: 6\r\nConnection: close\r\n\r\nsample")
            finally
                close(socket)
            end
        end
    end
    try
        url = "http://127.0.0.1:$port/sample"
        out = IOBuffer()
        @assert call(Downloads.request, url; output = out, timeout = 10).status == 200
        @assert String(take!(out)) == "sample"
        path = call(Downloads.download, url, joinpath(root, "download"); timeout = 10)
        @assert read(path, String) == "sample"
        wait(responder)
    finally
        close(server)
    end
end

text_and_display()
mktempdir() do root
    format_and_io(root)
    archives(root)
    download(root)
end
