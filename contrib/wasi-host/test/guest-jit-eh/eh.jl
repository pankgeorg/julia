# This file is a part of Julia. License is MIT: https://julialang.org/license

# The run-time side of the exceptions fixture (eh.cpp), loaded into an image built from
# guest-jit-worlds/image.jl. eh.cpp compiles the rt_* methods at run time; interp_*
# methods are never compiled and img_* methods have code in the image. EH_EH_OFFSET, the
# offset of a task's handler chain, is defined by eh.cpp before this file is loaded.

# The seed has Base's exception stack but neither its tasks (task.jl) nor the exception
# stack's array methods (errorshow.jl), which current_exceptions and its users need.
isdefined(Base, :current_task) || Core.eval(Base, :(current_task() = ccall(:jl_get_current_task, Ref{Task}, ())))
Core.eval(Base, quote
    size(s::ExceptionStack) = size(s.stack)
    getindex(s::ExceptionStack, i::Int) = s.stack[i]
end)

function rt_catch_interp(k::Int)
    try
        return -interp_raise(k)
    catch e
        return eh_kind(e)
    end
end
function rt_catch_img(k::Int)
    try
        return -img_raise(k)
    catch e
        return eh_kind(e)
    end
end
function rt_catch_rt(k::Int)
    try
        return -rt_raise(k)
    catch e
        return eh_kind(e)
    end
end

function rt_assign_catch(k::Int)
    s = 1
    t = Base.RefValue{Int}(-1)
    try
        s = xs_raise(1, k) + 10
        t = Base.RefValue{Int}(s * 3)
        ccall(:jl_gc_collect, Cvoid, (Cint,), 1)
        s = xs_raise(2, k) + 100
        t = Base.RefValue{Int}(s * 3)
        xs_raise(3, k)
        return s * 1000000 + t[] * 10
    catch
        return s * 1000000 + t[] * 10 + 1
    end
end

function rt_pre_catch(k::Int)
    s = xs_val(k * k + 7)
    try
        ccall(:jl_gc_collect, Cvoid, (Cint,), 1)
        xs_raise(1, k)
        return s
    catch
        return (k * k + 7) * 10 + 2
    end
end
function rt_pre_catch_obj(k::Int)
    s = xs_val(XS_OBJS[k + 1][])
    try
        ccall(:jl_gc_collect, Cvoid, (Cint,), 1)
        xs_churn(1000)
        xs_raise(1, k)
        return s
    catch
        return XS_OBJS[k + 1][] * 10 + 2
    end
end
function rt_pre_loop(k::Int)
    s = xs_val(k * k + 7) + xs_val(XS_OBJS[k + 1][])
    for i in 1:xs_val(0) + 3
        try
            s += xs_val(i)
            try
                i == 2 && ccall(:jl_gc_collect, Cvoid, (Cint,), 1)
                xs_raise(i % 3, k)
                s += 1
            catch
                s += (k * k + 7) * 100 + XS_OBJS[k + 1][]
            end
            xs_raise(i % 4, k)
            s += 2
        catch
            s += k * k + 7
        end
    end
    return s
end

# The task's frame chain head, handler chain and exception stack depth, as seen by an
# interpreted frame: equal across calls made from the same place unless the linear stack,
# the frame chain, the handlers or the exception stack leak.
eh_task() = ccall(:jl_get_current_task, Any, ())
eh_state() = (unsafe_load(Ptr{UInt}(ccall(:jl_get_pgcstack, Ptr{Cvoid}, ()))),
              unsafe_load(Ptr{UInt}(pointer_from_objref(eh_task()) + EH_EH_OFFSET)),
              ccall(:jl_excstack_state, UInt, (Any,), eh_task()))
const PROBES = Any[]
@noinline eh_probe() = (push!(PROBES, eh_state()); nothing)

@noinline function rt_loop_callee(i::Int)
    m = i % 4
    m == 0 && throw(EhErr(i))
    m == 1 && return interp_raise(2)
    m == 2 && return div(i, i - i)
    return i
end
function rt_loop(n::Int)
    s = 0
    for i in 1:n
        try
            try
                s += rt_loop_callee(i)
            finally
                s += 1
            end
        catch e
            e isa EhErr || e isa DivideError || rethrow()
            s += 2
        end
        (i == 1 || i == n) && eh_probe()
    end
    return s
end

function rt_rethrow(k::Int)
    try
        try
            rt_raise(k)
        catch e
            e isa EhErr && rethrow()
            rethrow(EhErr(100 + eh_kind(e)))
        end
    catch e2
        return e2 isa EhErr ? e2.x : -1
    end
    return 0
end

function rt_finally_throw(k::Int)
    log = 0
    try
        try
            rt_raise(k)
        finally
            log += 1
            k == 2 && throw(EhErr(50))
        end
    catch e
        log += 10
        return (e isa EhErr ? e.x : eh_kind(e)) * 1000 + length(current_exceptions()) * 100 + log
    end
    return log
end

# Run-time, image, interpreted and run-time frames between the throw and the handler.
function rt_bt_outer(k::Int)
    try
        img_bt_mid(k)
    catch
        return catch_backtrace()
    end
    return nothing
end
@noinline rt_inl_outer(k::Int) = eh_inl(k) + 1

# Inference does not model stack overflow, natively as here. rt_deep is inferred not to
# throw, so the optimizer removes rt_so_elided's handler and the error reaches its caller.
# rt_deep_throwy may throw, so rt_so_catch keeps its handler; what it throws has no inferred
# type, since a catch variable takes the callee's inferred exception type even when the
# exception caught is a StackOverflowError.
@noinline rt_deep(n::Int) = n == 0 ? 0 : rt_deep(n - 1) + 1
function rt_so_elided(n::Int)
    try
        return rt_deep(n)
    catch e
        return -eh_kind(e)
    end
end
@noinline rt_deep_throwy(n::Int) = n == 0 ? 0 : n < 0 ? throw(Base.inferencebarrier(EhErr(n))) : rt_deep_throwy(n - 1) + 1
function rt_so_catch(n::Int)
    try
        return rt_deep_throwy(n)
    catch e
        return -eh_kind(e)
    end
end

# An interrupt is raised at a loop poll, which inference does not model: rt_interrupt_elided's
# loop is inferred not to throw, so its handler is removed, natively as here, and the
# interrupt reaches the caller's. rt_interrupt_loop's loop may throw, so it keeps its handler.
function rt_interrupt_elided(n::Int)
    i = 0
    try
        while true
            i += n
        end
    catch e
        return eh_kind(e)
    end
    return i
end
function rt_interrupt_loop(n::Int)
    i = 0
    try
        while true
            i += n
            i == 0 && throw(Base.inferencebarrier(EhErr(i)))
        end
    catch e
        return eh_kind(e)
    end
    return i
end

# The body of a task that runs rt_interrupt_loop: a task's polls suspend to the host, which
# delivers the interrupt meanwhile; the fixture's own execution never suspends.
const EH_INTERRUPTED = Base.RefValue{Any}(nothing)
function eh_interrupt_body()
    EH_INTERRUPTED[] = try
        EH_K[] == 1 ? rt_interrupt_loop(1) : rt_interrupt_elided(1)
    catch e
        (:escaped, e)
    end
    eh_switch(EH_ROOT[])
end

# The body of a task that runs image code calling rt_suspend; it records what returned or
# was thrown, then switches back to EH_ROOT for good.
const EH_K = Base.RefValue{Int}(0)
const EH_RESULT = Base.RefValue{Any}(nothing)
const EH_T = Base.RefValue{Any}(nothing)
function eh_suspend_body()
    EH_RESULT[] = try
        img_suspend_mid(EH_K[])
    catch e
        (eh_kind(e), (e::EhErr).x)
    end
    eh_switch(EH_ROOT[])
end

# Requests that fail inside the compiler (eh-compiler). Each method runs interpreted until
# it is compiled; cf_unsupported's llvmcall, whose function no library defines, is never run.
const CF_IR = Int === Int64 ?
    "declare i64 @cf_no_such_function(i64)\ndefine i64 @entry(i64 %a) {\n%b = call i64 @cf_no_such_function(i64 %a)\nret i64 %b\n}" :
    "declare i32 @cf_no_such_function(i32)\ndefine i32 @entry(i32 %a) {\n%b = call i32 @cf_no_such_function(i32 %a)\nret i32 %b\n}"
Core.eval(Main, :(cf_unsupported(k::Int) =
    k > 1000 ? Core.Intrinsics.llvmcall(($CF_IR, "entry"), Int, Tuple{Int}, k) : k + 1))
function cf_oom(k::Int)
    v = Any[k, k + 1]
    return v[1]::Int * 10 + v[2]::Int
end
function cf_oom_emit(k::Int)
    v = Any[k, k + 1]
    return v[1]::Int * 10 + v[2]::Int
end
cf_refused(k::Int) = k * 3
cf_pending(k::Int) = k * 5
cf_install(k::Int) = k * 7
cf_after(k::Int) = k * 11
cf_last(k::Int) = k * 13
const CEILING_HOLD = Any[nothing]

# Requests made deep in a recursion (eh-stack-deep), with compilation on first call:
# sd_recur recurses n frames, then calls EH_TARGET for the first time, which compiles it there.
const EH_TARGET = Base.RefValue{Any}(nothing)
@noinline function sd_recur(n::Int, k::Int)
    n == 0 && return (EH_TARGET[])(k)::Int
    return sd_recur(n - 1, k) + 0
end
sd_noop(k::Int) = k
sd_1(k::Int) = k * 2 + 1
sd_2(k::Int) = k * 2 + 2
sd_3(k::Int) = k * 2 + 3
sd_4(k::Int) = k * 2 + 4
sd_5(k::Int) = k * 2 + 5
sd_6(k::Int) = k * 2 + 6
