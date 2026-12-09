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

# The image collector (jl_set_collect_and_infer_func): the compiler's for the listed
# signatures, keeping code for them alone.
const compile_list = Any[Tuple{typeof(img_leaf), Int}, Tuple{typeof(img_loop), Int}]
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
