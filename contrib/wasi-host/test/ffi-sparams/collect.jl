# This file is a part of Julia. License is MIT: https://julialang.org/license

function collect_ffi(worlds, trim, external_linkage, worklist, modules, all, init_order, foreign_cis)
    code = Any[]
    entries = Any[]
    function add!(mi)
        src = ccall(:jl_uncompress_ir, Any, (Any, Ptr{Cvoid}, Any), mi.def, Base.C_NULL, mi.def.source)
        if mi.def.name === :make_bare_ret
            # The frontend rejects bare return TypeVars. Exercise that lowered form directly.
            found = false
            for stmt in src.code
                if stmt isa Expr && stmt.head === :cfunction
                    stmt.args[3] = mi.def.sig.var
                    found = true
                end
            end
            @assert found
        end
        ci = ccall(:jl_get_method_uninferred, Any, (Any, Any, UInt, UInt, Any, Any),
                   mi, Any, UInt(1), Base.typemax(UInt), src.debuginfo, Core.svec())
        Base.push!(code, ci, src)
        Base.push!(entries, ci)
    end
    world = ccall(:jl_get_world_counter, UInt, ())
    for (f, tt) in CallbackTypes.templates
        sig = Tuple{typeof(f), tt.parameters...}
        mi = ccall(:jl_get_specialization1, Any, (Any, UInt), sig, world)
        add!(ccall(:jl_get_unspecialized, Any, (Any,), mi.def))
    end
    for tt in CallbackTypes.specializations
        mi = ccall(:jl_get_specialization1, Any, (Any, UInt), tt, world)
        @assert mi.specTypes === tt
        add!(mi)
    end
    return Core.svec(code, entries)
end

ccall(:jl_set_collect_and_infer_func, Cvoid, (Any,), collect_ffi)
Core.Intrinsics.pointerset(Core.Intrinsics.cglobal(:jl_typeinf_world, UInt),
                           ccall(:jl_get_world_counter, UInt, ()), 1, 1)
