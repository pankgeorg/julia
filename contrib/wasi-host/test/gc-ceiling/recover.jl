# This file is a part of Julia. License is MIT: https://julialang.org/license

function fill_libc()
    first = Ptr{Ptr{Cvoid}}(0)
    size = 64 * 1024 * 1024
    while size >= sizeof(Ptr{Cvoid})
        block = ccall(:malloc, Ptr{Ptr{Cvoid}}, (Csize_t,), size)
        if block == C_NULL
            size ÷= 2
        else
            unsafe_store!(block, first)
            first = block
        end
    end
    return first
end

function free_libc(first)
    while first != C_NULL
        next = unsafe_load(first)
        ccall(:free, Cvoid, (Ptr{Cvoid},), first)
        first = Ptr{Ptr{Cvoid}}(next)
    end
end

program_break() = ccall(:sbrk, Ptr{Cvoid}, (Int,), 0)

function allocate!(holder, bytes)
    holder[1] = Vector{UInt8}(undef, bytes)
    return nothing
end

function register_finalizers!(holder, count, finish)
    holder[] = [finalizer(finish, Ref(i)) for i in 1:count]
    return nothing
end

function set_weak_target!(weak)
    target = Ref(41)
    for ref in weak
        ref.value = target
    end
    return nothing
end

function pressure(rounds)
    bytes = 4 * 1024 * 1024
    n = 4096
    hold = Vector{Union{Nothing,Vector{UInt8}}}(nothing, 1)
    finalizations = Ref(0)
    with_finalizers = Ref{Any}(nothing)
    finalize_one(_) = (finalizations[] += 1; nothing)
    for round in 1:rounds
        allocate!(hold, 2 * bytes)
        weak = [WeakRef(nothing) for _ in 1:n]
        register_finalizers!(with_finalizers, n, finalize_one)
        for _ in 1:4
            GC.gc(false)
        end
        set_weak_target!(weak)

        filled = fill_libc()
        brk = program_break()
        @assert ccall(:sbrk, Ptr{Cvoid}, (Int,), 65536) == Ptr{Cvoid}(typemax(UInt))
        println("ceiling full ", round)
        flush(stdout)
        GC.gc()
        @assert program_break() == brk
        @assert first(weak).value === nothing
        try
            allocate!(hold, bytes)
            error("allocation succeeded at the ceiling")
        catch err
            err isa OutOfMemoryError || rethrow()
            hold[1] = nothing
        end
        with_finalizers[] = nothing
        println("ceiling caught ", round)
        GC.gc()
        @assert finalizations[] == round * n
        allocate!(hold, bytes)
        hold[1][1] = 0x5a
        @assert program_break() == brk
        println("ceiling recovered ", round, " finalized=", finalizations[])
        free_libc(filled)
        hold[1] = nothing
        GC.gc()
    end
end

pressure(6)
