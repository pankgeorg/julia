# This file is a part of Julia. License is MIT: https://julialang.org/license

using Downloads

const endpoint = ARGS[1] * "/fixture"
@assert isdefined(Downloads, :browser_http) "current image lacks the WASI Downloads patch"
@assert Downloads.browser_http(endpoint) "current image lacks browser HTTP v1"
println("browser fetch capability")

function fixture_body(path)
    sink = IOBuffer()
    @assert Downloads.request(endpoint * path; output=sink).status == 200
    return String(take!(sink))
end

function check_hook(f)
    err = try f() catch error; error end
    @assert err isa ArgumentError && occursin("curl easy hooks", err.msg)
end

function check_options()
    hook = (args...) -> error("curl hook ran")
    downloader = Downloads.Downloader()
    downloader.easy_hook = hook
    check_hook(() -> Downloads.request(endpoint * "/body"; downloader))
    Downloads.default_downloader!(downloader)
    try
        check_hook(() -> Downloads.request(endpoint * "/body"))
    finally
        Downloads.default_downloader!()
    end
    Downloads.EASY_HOOK[] = hook
    try
        check_hook(() -> Downloads.request(endpoint * "/body"))
    finally
        Downloads.EASY_HOOK[] = nothing
    end
    println("explicit, default downloader and global curl hooks rejected")
end

function check_proxy()
    mapped = "https://example.invalid"
    headers = ["Authorization" => "fixture", "Cookie" => "fixture", "X-Fixture" => "mapped"]
    response = Downloads.request(endpoint * "/body"; headers=["Authorization" => "fixture"])
    @assert ("x-credentials" => "authorization") in response.headers
    response = Downloads.request(mapped * "/body"; headers)
    @assert ("x-credentials" => "none") in response.headers
    @assert ("x-reply" => "mapped") in response.headers
    for path in ("/mapped-redirect", "/%2fbody", "/%252e%252e/body", "/%5cbody", "/ignored/..;/body")
        @assert Downloads.request(mapped * path; throw=false) isa Downloads.RequestError
    end
    @assert fixture_body("/redirect-hits") == "0"
    println("mapped paths, redirect confinement and credential stripping")
end

function check_guest_interrupt()
    interrupt = Base.Event()
    task = @async try
        Downloads.request(endpoint * "/stall?id=task"; interrupt)
    catch error
        error
    end
    for _ in 1:50
        fixture_body("/stall-state?id=task") == "waiting" && break
        sleep(0.01)
    end
    @assert fixture_body("/stall-state?id=task") == "waiting"
    schedule(task, InterruptException(); error=true)
    @assert fetch(task) isa InterruptException
    for _ in 1:50
        fixture_body("/stall-state?id=task") == "aborted" && break
        sleep(0.01)
    end
    @assert fixture_body("/stall-state?id=task") == "aborted"
    @assert fixture_body("/body") == "local response\n"
    println("interrupting the guest task aborts its connection and leaves the host usable")
end

struct BlockedUpload <: IO
    reading::Base.Event
    closed::Base.Event
    finish_close::Union{Nothing,Base.Event}
end
BlockedUpload(finish_close=nothing) = BlockedUpload(Base.Event(), Base.Event(), finish_close)
function Base.readbytes!(input::BlockedUpload, ::AbstractArray{UInt8}, ::Int)
    notify(input.reading)
    wait(input.closed)
    throw(EOFError())
end
function Base.close(input::BlockedUpload)
    notify(input.closed)
    input.finish_close === nothing || wait(input.finish_close)
end

function check_interrupted_join()
    finish_close = Base.Event()
    input, interrupt = BlockedUpload(finish_close), Base.Event()
    task = @async try
        Downloads.request(endpoint * "/blocked-upload"; input, interrupt)
    catch error
        error
    end
    wait(input.reading)
    head_status(fd) = Downloads.browser_io(Downloads.http_command(Downloads.HTTP_HEAD, Base.RawFD(fd)))
    fd = only(filter(fd -> head_status(fd) == Base.UV_EAGAIN, 0:63))
    try
        notify(interrupt)
        wait(input.closed)
        yield()
        @assert !istaskdone(task)
        schedule(task, InterruptException(); error=true)
        @assert fetch(task) isa InterruptException
        @assert head_status(fd) == Base.UV_EBADF
    finally
        notify(finish_close)
    end
    println("interrupting the cancellation join leaves no request descriptor")
end

function check_upload_end()
    response = Downloads.request(endpoint * "/early-upload"; input=IOBuffer("upload"), timeout=2)
    @assert response.status == 413
    input, interrupt = BlockedUpload(), Base.Event()
    task = @async Downloads.request(endpoint * "/blocked-upload"; input, interrupt, timeout=1, throw=false)
    wait(input.reading)
    notify(interrupt)
    failure = fetch(task)
    @assert failure isa Downloads.RequestError && failure.code == Int(Downloads.Curl.CURLE_ABORTED_BY_CALLBACK)
    println("early HTTP 413 and cancellation while the upload waits on guest input")
end

function check_downloads()
    result = IOBuffer()
    response = Downloads.request(endpoint * "/redirect"; output=result,
                                 headers=["X-Fixture" => "test"])
    @assert response.status == 200 && endswith(response.url, "/body")
    @assert ("x-reply" => "test") in response.headers
    @assert String(take!(result)) == "local response\n"
    @assert Downloads.request(endpoint * "/body").status == 200
    @assert Downloads.request(endpoint * "/missing").status == 404
    failure = try Downloads.download(endpoint * "/missing", devnull) catch err; err end
    @assert failure isa Downloads.RequestError && failure.response.status == 404
    println("GET, HEAD, redirect, headers and 404")

    failure = Downloads.request(endpoint * "/drop"; output=result, throw=false)
    @assert failure isa Downloads.RequestError && failure.response.status == 200
    @assert failure.code == Int(Downloads.Curl.CURLE_RECV_ERROR)
    @assert String(take!(result)) == "partial"
    path = "/tmp/partial"
    failure = Downloads.request(endpoint * "/drop"; output=path, throw=false)
    @assert failure isa Downloads.RequestError && failure.response.status == 200
    @assert read(path, String) == "partial"
    failure = try Downloads.request(endpoint * "/drop"; output=path) catch error; error end
    @assert failure isa Downloads.RequestError && !isfile(path)
    failure = Downloads.request(endpoint * "/stall"; timeout=0.1, throw=false)
    @assert failure isa Downloads.RequestError && failure.code == Int(Downloads.Curl.CURLE_OPERATION_TIMEDOUT)
    interrupt = Base.Event()
    timer = Timer(_ -> notify(interrupt), 0.1)
    try
        failure = Downloads.request(endpoint * "/stall"; interrupt, throw=false)
        @assert failure isa Downloads.RequestError && failure.code == Int(Downloads.Curl.CURLE_ABORTED_BY_CALLBACK)
    finally
        close(timer)
    end
    println("drop, timeout and cancellation")

    tasks = map(1:2) do n
        @async begin
            sink = IOBuffer()
            response = Downloads.request(endpoint * "/parallel?$n"; output=sink)
            @assert response.status == 200
            String(take!(sink))
        end
    end
    @assert fetch.(tasks) == ["overlapped", "overlapped"]
    println("two concurrent requests overlapped at the server")
end

mutable struct CountingSink <: IO
    size::Int
    largest::Int
end
function Base.unsafe_write(sink::CountingSink, p::Ptr{UInt8}, n::UInt)
    @assert unsafe_load(p) == unsafe_load(p, n) == 0x5a
    sink.size += n
    sink.largest = max(sink.largest, n)
    return n
end
Base.flush(::CountingSink) = nothing

function check_large()
    sink = CountingSink(0, 0)
    counts = Int[]
    Downloads.download(endpoint * "/large", sink; progress=(total, now) -> begin
        @assert total == 100_000_000
        push!(counts, now)
    end)
    @assert sink.size == last(counts) == 100_000_000 && sink.largest <= 65536
    @assert issorted(counts) && length(counts) >= 1526
    println("streamed ", sink.size, " bytes; largest write ", sink.largest, "; progress updates ", length(counts))
    counts_wide = Tuple{Int64,Int64}[]
    Downloads.request(endpoint * "/wide"; progress=(total::Int64, now::Int64) -> push!(counts_wide, (total, now)))
    @assert counts_wide == [(Int64(4_295_032_832), Int64(0))]
    println("64-bit advertised length ", only(counts_wide)[1])
end

check_options()
let urls = (endpoint * "/cache-listing", "https://example.invalid/cache-listing")
    listings = map(url -> read(Downloads.download(url), String), urls)
    @assert all(listing -> startswith(listing, "/registry/"), listings) repr(listings)
    println("direct and mapped downloads bypassed the cached fallback page")
end
check_downloads()
check_guest_interrupt()
check_proxy()
check_upload_end()
check_interrupted_join()
check_large()

if length(ARGS) > 1 && ARGS[2] == "pkg"
    include("/pkg-downloads.jl")
end
