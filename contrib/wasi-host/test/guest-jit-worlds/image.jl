# This file is a part of Julia. License is MIT: https://julialang.org/license

# The program of a small image with compiled code, written by a guest Julia from the seed:
# img_leaf and img_loop get code; rt_leaf, which img_loop calls, is inferred but left
# without code, so img_loop reaches it through jl_invoke.
@noinline img_leaf(x::Int) = x * 5 + 2
@noinline rt_leaf(x::Int) = x * 3 + 1
function img_loop(n::Int)
    s = 0
    i = 1
    while i <= n
        s += rt_leaf(i)
        i += 1
    end
    return s
end

# Exceptions across frames (guest-jit-eh/eh.cpp). The img_* methods get code; interp_raise,
# interp_bt_mid, rt_raise, rt_spin and rt_suspend are inferred but get none, so image code
# reaches them through jl_invoke: interp_* stay interpreted and rt_* are compiled at run time.
# The three throwers have the same body, one line per kind of exception.
struct EhErr <: Exception
    x::Int
end
const EH_VEC = [1, 2, 3]
const EH_DYN = Base.RefValue{Any}("not an Int")
@noinline eh_dyn(x::Int) = x
eh_kind(@nospecialize e) = e isa ErrorException ? 1 : e isa EhErr ? 2 : e isa BoundsError ? 3 :
    e isa MethodError ? 4 : e isa DivideError ? 5 : e isa InterruptException ? 6 :
    e isa StackOverflowError ? 7 : 0
@noinline function interp_raise(k::Int)
    k == 1 && error("raised")
    k == 2 && throw(EhErr(k))
    k == 3 && return EH_VEC[k + 1]
    k == 4 && return eh_dyn(EH_DYN[])
    k == 5 && return div(k, k - 5)
    return k
end
@noinline function img_raise(k::Int)
    k == 1 && error("raised")
    k == 2 && throw(EhErr(k))
    k == 3 && return EH_VEC[k + 1]
    k == 4 && return eh_dyn(EH_DYN[])
    k == 5 && return div(k, k - 5)
    return k
end
@noinline function rt_raise(k::Int)
    k == 1 && error("raised")
    k == 2 && throw(EhErr(k))
    k == 3 && return EH_VEC[k + 1]
    k == 4 && return eh_dyn(EH_DYN[])
    k == 5 && return div(k, k - 5)
    return k
end
function img_catch_interp(k::Int)
    try
        return -interp_raise(k)
    catch e
        return eh_kind(e)
    end
end
function img_catch_img(k::Int)
    try
        return -img_raise(k)
    catch e
        return eh_kind(e)
    end
end
function img_catch_rt(k::Int)
    try
        return -rt_raise(k)
    catch e
        return eh_kind(e)
    end
end
# A variable and a heap value assigned between throwing calls in a `try`, with a full
# collection between them, read in the `catch` (guest-jit-eh/eh.jl has the run-time copy).
@noinline xs_raise(i::Int, k::Int) = i == k ? throw(EhErr(i)) : i
function img_assign_catch(k::Int)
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
# Julia keeps every variable a `catch` reads, arguments too, in a PhiC slot it stores before
# the `try`. What reaches a `catch` as an SSA value from before the `try`, live across the
# handler's setjmp, which wasm keeps in memory for the catch (src/wasm-setjmp.cpp), is the
# handler's own state (the task, the exception stack's depth) and what was loaded before it,
# such as the address of a constant object. img_pre_catch's `catch` reads its argument after
# a full collection; img_pre_catch_obj's reads an object through that address after a full
# collection and more allocation; img_pre_loop does both in a loop with a nested `try`
# (guest-jit-eh/eh.jl has the run-time copies).
@noinline xs_val(k::Int) = k * 7 + 3
@noinline function xs_churn(n::Int)
    v = Any[]
    for i in 1:n
        push!(v, Base.RefValue{Int}(-i))
    end
    return length(v)
end
const XS_OBJS = ntuple(i -> Base.RefValue{Int}(i * 11 + 5), 4)
function img_pre_catch(k::Int)
    s = xs_val(k * k + 7)
    try
        ccall(:jl_gc_collect, Cvoid, (Cint,), 1)
        xs_raise(1, k)
        return s
    catch
        return (k * k + 7) * 10 + 2
    end
end
function img_pre_catch_obj(k::Int)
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
function img_pre_loop(k::Int)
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
# A backtrace through every kind of frame: run-time, image, interpreted, run-time.
@noinline interp_bt_mid(k::Int) = rt_raise(k) + 1
@noinline img_bt_mid(k::Int) = interp_bt_mid(k) + 1
# A throw inlined into its caller.
@inline eh_inl(k::Int) = k == 2 ? throw(EhErr(k)) : k
@noinline img_inl_outer(k::Int) = eh_inl(k) + 1
# A task suspended inside a try of run-time code called from image code: it switches to
# EH_ROOT, takes EH_MAILBOX when resumed, then spins long enough for a host suspension.
const EH_ROOT = Base.RefValue{Any}(nothing)
const EH_MAILBOX = Base.RefValue{Int}(0)
eh_switch(@nospecialize t) = (ccall(:jl_set_next_task, Cvoid, (Any,), t); ccall(:jl_switch, Cvoid, ()); nothing)
@noinline function rt_spin(ms::Int)
    t0 = ccall(:jl_hrtime, UInt64, ())
    n = 0
    while ccall(:jl_hrtime, UInt64, ()) - t0 < UInt64(ms) * 0x00000000000f4240
        n += 1
    end
    return n
end
@noinline function rt_suspend(k::Int)
    r = 0
    try
        eh_switch(EH_ROOT[])
        v = EH_MAILBOX[]
        rt_spin(40)
        k >= 2 && throw(EhErr(v))
        r = v
    catch e
        k == 3 && rethrow()
        r = -1000 * eh_kind(e) - (e isa EhErr ? e.x : 0)
    end
    return r
end
@noinline img_suspend_mid(k::Int) = rt_suspend(k) + 1

# The image collector (jl_set_collect_and_infer_func): the compiler's for the listed
# signatures, keeping code for them alone.
const compile_list = Any[Tuple{typeof(img_leaf), Int}, Tuple{typeof(img_loop), Int},
    Tuple{typeof(eh_kind), Any}, Tuple{typeof(img_raise), Int}, Tuple{typeof(img_catch_interp), Int},
    Tuple{typeof(img_catch_img), Int}, Tuple{typeof(img_catch_rt), Int}, Tuple{typeof(img_bt_mid), Int},
    Tuple{typeof(img_inl_outer), Int}, Tuple{typeof(img_suspend_mid), Int},
    Tuple{typeof(xs_raise), Int, Int}, Tuple{typeof(img_assign_catch), Int},
    Tuple{typeof(xs_val), Int}, Tuple{typeof(xs_churn), Int},
    Tuple{typeof(img_pre_catch), Int}, Tuple{typeof(img_pre_catch_obj), Int}, Tuple{typeof(img_pre_loop), Int}]
function collect_listed(worlds::Vector{UInt}, trim_mode::UInt8, external_linkage::Bool,
                        newmodules, mod_array, all::Bool, init_order::Vector{Any}, ext_foreign_cis::Vector{Any})
    mis = Any[]
    for tt in compile_list
        push!(mis, ccall(:jl_get_specialization1, Any, (Any, UInt), tt, worlds[end]))
    end
    result = Base.Compiler.typeinf_ext_toplevel(mis, worlds, trim_mode, external_linkage)
    codeinfos = result[1]
    kept = Any[]
    i = 1
    while i <= length(codeinfos)
        item = codeinfos[i]
        if item isa Core.CodeInstance
            listed = false
            for mi in mis
                listed |= Base.Compiler.get_ci_mi(item) === mi
            end
            if listed
                push!(kept, item)
                push!(kept, codeinfos[i + 1])
            end
            i += 2
        else
            i += 1
        end
    end
    length(kept) == 2 * length(mis) || error("the compiler did not return code for every listed signature")
    return Core.svec(kept, result[2])
end
ccall(:jl_set_collect_and_infer_func, Cvoid, (Any,), collect_listed)
# The runtime calls the collector in the inference world, which is from before it was defined.
Core.Intrinsics.pointerset(Core.Intrinsics.cglobal(:jl_typeinf_world, UInt), ccall(:jl_get_world_counter, UInt, ()), 1, 1)
