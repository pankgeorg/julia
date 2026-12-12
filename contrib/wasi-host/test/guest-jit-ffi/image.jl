# This file is a part of Julia. License is MIT: https://julialang.org/license

# The program of the foreign-call fixture's image, written by a guest Julia from the seed:
# the image-code counterparts of the run-time methods of ffi.jl. The img_* methods get
# code; jf_* are the C oracles of jitffi.c, linked with the image.
@noinline img_add(a::Int64, b::Int64) = ccall(:jf_add, Int64, (Int64, Int64), a, b)
function img_add_loop(n::Int64)
    s = Int64(0)
    i = Int64(1)
    while i <= n
        s = ccall(:jf_add, Int64, (Int64, Int64), s, i)
        i += Int64(1)
    end
    return s
end
@noinline img_big(a::Int64, k::Int64) =
    ccall(:jf_big_scale, NTuple{4, Int64}, (NTuple{4, Int64}, Int64), (a, a + 1, a + 2, a + 3), k)
# Calls a function value through a C frame (jf_apply) and catches what it throws.
const IMG_F = Base.RefValue{Any}(nothing)
img_trampoline(x::Int64) = (IMG_F[](x))::Int64
function img_apply(@nospecialize(f), x::Int64)
    IMG_F[] = f
    cf = @cfunction(img_trampoline, Int64, (Int64,))
    return ccall(:jf_apply, Int64, (Ptr{Cvoid}, Int64), cf, x)
end
# The image's own @cfunction wrapper.
img_cfunction_pointer() = @cfunction(img_trampoline, Int64, (Int64,))
# Pointer calls in image code: of its own wrapper, of a pointer it is given, and in loops
# through one pointer and two alternating ones.
img_call_own(x::Int64) = ccall(img_cfunction_pointer(), Int64, (Int64,), x)
img_call_ptr(p::Ptr{Cvoid}, x::Int64) = ccall(p, Int64, (Int64,), x)
function img_ptr_loop(p::Ptr{Cvoid}, n::Int64)
    s = Int64(0)
    i = Int64(1)
    while i <= n
        s = ccall(p, Int64, (Int64, Int64), s, i)
        i += Int64(1)
    end
    return s
end
function img_ptr_alt_loop(p::Ptr{Cvoid}, q::Ptr{Cvoid}, n::Int64)
    s = Int64(0)
    i = Int64(1)
    while i <= n
        r = (i & Int64(1)) == Int64(0) ? p : q
        s = ccall(r, Int64, (Int64, Int64), s, i)
        i += Int64(1)
    end
    return s
end
# Named calls of functions the image's producer does not link: checked when the image
# first finds them in the module it runs in. The second has the wrong type.
img_tick_drop() = (t = ccall(:jf_tick, Cint, ()); ccall(:jf_tick, Cvoid, ()); ccall(:jf_tick, Cint, ()) - t)
img_bad_named(x::Int32) = ccall(:jf_add, Int32, (Int32,), x)
img_width_arg(x::Cint) = ccall(:jf_add, Int64, (Cint, Int64), x, Int64(1))
img_width_void(p::Ptr{Cvoid}, x::Cint) = ccall((:picosat_assume, "libpicosat"), Cint, (Ptr{Cvoid}, Cint), p, x)
img_width_variadic(x::Int64) = @ccall jf_vsum("jdi"::Ptr{UInt8}; x::Int64, 2.0::Float64, Cint(3)::Cint)::Cint
img_width_wrapped(x::Cint) = ccall(:jf_width_wrapped, Int64, (Cint,), x)
img_width_wide() = ccall(:jf_width_wide, Cvoid, (Cint, Int64), Cint(0), Int64(0))
img_width_integer(x::Cint) = ccall(:jf_width_integer, Int64, (Cint,), x)
img_width_lib = "libjitffi"
img_width_vector(x::Cint) = ccall((:jf_width_vector, img_width_lib), Tuple{VecElement{Cint}}, (Cint,), x)
img_width_vector_ptr(p::Ptr{Cvoid}, x::Cint) = ccall(p, Tuple{VecElement{Cint}}, (Cint,), x)
img_width_undeclared() = ccall(:jf_width_undeclared, Cvoid, ())
img_width_declared() = ccall(:jf_width_declared, Cvoid, ())
function img_catch(@nospecialize(f), x::Int64)
    try
        return f(x)
    catch e
        return -1000 - (e isa ErrorException ? 1 : e isa DomainError ? 2 : 0)
    end
end

struct RefAggregate
    cell::Base.RefValue{Int64}
    offset::Int64
end
img_ref_identity(x::RefAggregate) = x
img_ref_pointer() = @cfunction(img_ref_identity, RefAggregate, (RefAggregate,))
img_ref_call(p::Ptr{Cvoid}, x::RefAggregate) = ccall(p, RefAggregate, (RefAggregate,), x)

# The image collector (jl_set_collect_and_infer_func): the compiler's for the listed
# signatures, keeping code for them alone.
const compile_list = Any[Tuple{typeof(img_add), Int64, Int64}, Tuple{typeof(img_add_loop), Int64},
    Tuple{typeof(img_ref_identity), RefAggregate}, Tuple{typeof(img_ref_pointer)},
    Tuple{typeof(img_ref_call), Ptr{Cvoid}, RefAggregate},
    Tuple{typeof(img_big), Int64, Int64}, Tuple{typeof(img_trampoline), Int64},
    Tuple{typeof(img_apply), Any, Int64}, Tuple{typeof(img_catch), Any, Int64},
    Tuple{typeof(img_cfunction_pointer)}, Tuple{typeof(img_call_own), Int64},
    Tuple{typeof(img_call_ptr), Ptr{Cvoid}, Int64}, Tuple{typeof(img_ptr_loop), Ptr{Cvoid}, Int64},
    Tuple{typeof(img_ptr_alt_loop), Ptr{Cvoid}, Ptr{Cvoid}, Int64}, Tuple{typeof(img_tick_drop)},
    Tuple{typeof(img_bad_named), Int32}, Tuple{typeof(img_width_arg), Cint},
    Tuple{typeof(img_width_void), Ptr{Cvoid}, Cint}, Tuple{typeof(img_width_variadic), Int64},
    Tuple{typeof(img_width_wrapped), Cint}, Tuple{typeof(img_width_wide)}, Tuple{typeof(img_width_integer), Cint},
    Tuple{typeof(img_width_vector), Cint}, Tuple{typeof(img_width_vector_ptr), Ptr{Cvoid}, Cint},
    Tuple{typeof(img_width_undeclared)}, Tuple{typeof(img_width_declared)}]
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
