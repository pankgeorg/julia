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
# A function pointer that no library lists: the image's own @cfunction wrapper.
img_cfunction_pointer() = @cfunction(img_trampoline, Int64, (Int64,))
function img_catch(@nospecialize(f), x::Int64)
    try
        return f(x)
    catch e
        return -1000 - (e isa ErrorException ? 1 : e isa DomainError ? 2 : 0)
    end
end

# The image collector (jl_set_collect_and_infer_func): the compiler's for the listed
# signatures, keeping code for them alone.
const compile_list = Any[Tuple{typeof(img_add), Int64, Int64}, Tuple{typeof(img_add_loop), Int64},
    Tuple{typeof(img_big), Int64, Int64}, Tuple{typeof(img_trampoline), Int64},
    Tuple{typeof(img_apply), Any, Int64}, Tuple{typeof(img_catch), Any, Int64},
    Tuple{typeof(img_cfunction_pointer)}]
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
