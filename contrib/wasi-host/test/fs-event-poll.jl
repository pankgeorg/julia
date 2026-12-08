# This file is a part of Julia. License is MIT: https://julialang.org/license

using FileWatching

host_yields() = ccall(:jl_wasm_host_yield_count, UInt64, ())

function poll(n)
    before = host_yields()
    start = time_ns()
    for _ in 1:n
        ccall(:jl_process_events, Cint, ())
    end
    return (time_ns() - start) / n, host_yields() - before
end

function sample(label, n)
    values = [poll(n) for _ in 1:5]
    println(label, " calls=", n, " ns/poll and host yields per sample=", values)
    return values
end

poll(10_000)
sample("idle", 200_000)
mktempdir() do path
    watch = FileWatching.FolderMonitor(path)
    try
        poll(10_000)
        n = 10_000
        values = sample("active", n)
        if isempty(ARGS)
            @assert all(sample -> sample[2] == n, values)
        end
    finally
        close(watch)
    end
end
sample("closed", 200_000)
