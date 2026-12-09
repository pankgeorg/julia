# This file is a part of Julia. License is MIT: https://julialang.org/license

# The image holds LoopPoll's roots inferred and optimized by the guest's Compiler,
# with their callees, and nothing else.
function collect_loop_poll(worlds, trim, external_linkage, worklist, modules, all, init_order, foreign_cis)
    world = ccall(:jl_get_world_counter, UInt, ())
    mis = Any[]
    for tt in LoopPoll.roots
        push!(mis, ccall(:jl_get_specialization1, Any, (Any, UInt), tt, world))
    end
    return Base.Compiler.typeinf_ext_toplevel(mis, UInt[world], Base.Compiler.TRIM_NO, false)
end

ccall(:jl_set_collect_and_infer_func, Cvoid, (Any,), collect_loop_poll)
Core.Intrinsics.pointerset(Core.Intrinsics.cglobal(:jl_typeinf_world, UInt),
                           ccall(:jl_get_world_counter, UInt, ()), 1, 1)
