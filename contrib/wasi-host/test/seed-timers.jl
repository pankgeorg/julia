# This file is a part of Julia. License is MIT: https://julialang.org/license

# The Compiler seed carries no task library. Load the real timer code with
# a single-task condition that blocks in the runtime's libuv scheduler.
if !isdefined(Base, :Timer)
    Core.eval(Base, :(module Sys
        const KERNEL = :WASI
    end))
    Core.eval(Base, :(module Libc
        malloc(n) = ccall(:malloc, Ptr{Cvoid}, (Csize_t,), n)
        free(p) = ccall(:free, Cvoid, (Ptr{Cvoid},), p)
    end))
    Core.eval(Base, quote
        const Dict = IdDict
        function uv_asynccb end
        function uv_signalcb end
        function uv_timercb end
        isinteger(x::AbstractFloat) = iszero(x - trunc(x))
        const _sizeof_uv_timer = ccall(:uv_handle_size, Csize_t, (Int32,), Int32(13)) # UV_TIMER
        current_task() = ccall(:jl_get_current_task, Ref{Task}, ())
        eventloop() = ccall(:jl_global_event_loop, Ptr{Cvoid}, ())
        iolock_begin() = ccall(:jl_iolock_begin, Cvoid, ())
        iolock_end() = ccall(:jl_iolock_end, Cvoid, ())
        associate_julia_struct(p, x) = ccall(:jl_uv_associate_julia_struct, Cvoid, (Ptr{Cvoid}, Any), p, x)
        disassociate_julia_struct(p) = ccall(:jl_uv_disassociate_julia_struct, Cvoid, (Ptr{Cvoid},), p)
        preserve_handle(x) = nothing
        unpreserve_handle(x) = nothing

        macro handle_as(handle, type)
            return quote
                p = ccall(:uv_handle_get_data, Ptr{Cvoid}, (Ptr{Cvoid},), $(esc(handle)))
                p == C_NULL && return
                unsafe_pointer_to_objref(p)::$(esc(type))
            end
        end
        macro lock(lock, body)
            return esc(body)
        end
        macro task(body)
            return :(Task(() -> $(esc(body))))
        end
        mutable struct ThreadSynchronizer
            ready::Bool
            ThreadSynchronizer() = new(false)
        end
        lock(::ThreadSynchronizer) = nothing
        unlock(::ThreadSynchronizer) = nothing
        function notify(cond::ThreadSynchronizer, ready)
            cond.ready = true
            ccall(:jl_wakeup_thread, Cvoid, (Int16,), Int16(0))
        end
        function wait(cond::ThreadSynchronizer)
            if !cond.ready
                dequeue(c) = c.ready ? current_task() : nothing
                empty() = !cond.ready
                ccall(:jl_task_get_next, Ref{Task}, (Any, Any, Any), dequeue, cond, empty)
            end
            cond.ready = false
            return true
        end
    end)
    Core.include(Base, "osutils.jl")
    Core.include(Base, "asyncevent.jl")
end

function check_timers()
    start = Base.time_ns()
    wall = ccall(:jl_clock_now, Float64, ())
    Base.sleep(30)
    @assert Base.time_ns() - start >= 30_000_000_000
    @assert ccall(:jl_clock_now, Float64, ()) - wall >= 30

    start = Base.time_ns()
    t = Base.Timer(30)
    Base.wait(t)
    Base.close(t)
    @assert Base.time_ns() - start >= 30_000_000_000

    start = Base.time_ns()
    @assert Base.timedwait(() -> false, 35; pollint=10) === :timed_out
    @assert Base.time_ns() - start >= 35_000_000_000

    # libc waits on a WASI clock subscription.
    start = Base.time_ns()
    @assert ccall(:usleep, Cint, (UInt32,), UInt32(500_000)) == 0
    @assert Base.time_ns() - start >= 500_000_000
    Core.println("producer timers: sleep, Timer, timedwait and WASI usleep passed")
end
check_timers()
