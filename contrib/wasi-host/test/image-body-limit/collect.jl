# This file is a part of Julia. License is MIT: https://julialang.org/license

# collect.jl GENERATED MODE: the code of the image, with the generated methods:
#   boxed     the large and control methods compiled as a staged image compiles
#             a method it does not infer: the unspecialized instance, with its
#             lowered source and the generic calling convention;
#   inferred  the large and control methods inferred for (Any, Int, Int, Int),
#             with their callees;
#   mixed     the boxed large and control methods, and the large method and
#             its caller inferred for (Any, Int, Int, Int): the caller calls
#             the large specialization directly.
Base.include(Base, Core.ARGS[end - 1])

const fixture_mode = Core.ARGS[end]
const original_hook = Core.Intrinsics.pointerref(cglobal(:jl_collect_and_infer_func, Any), 1, 1)
const original_world = Core.Intrinsics.pointerref(cglobal(:jl_typeinf_world, UInt), 1, 1)

function fixture_method(name)
    method = Base.RefValue{Any}(nothing)
    Base.visit(Core.methodtable) do m
        m.module === Base && m.name === name && (method[] = m)
        return true
    end
    return method[]::Core.Method
end

function inferred(names)
    world = ccall(:jl_get_world_counter, UInt, ())
    roots = Any[ccall(:jl_specializations_get_linfo, Any, (Any, Any, Any), fixture_method(name),
                      Tuple{typeof(getfield(Base, name)), Any, Int, Int, Int}, Core.svec()) for name in names]
    return Base.Compiler.typeinf_ext_toplevel(roots, UInt[world], Base.Compiler.TRIM_NO, false)
end

function boxed!(sources, instances, names)
    for name in names
        m = fixture_method(name)
        mi = ccall(:jl_get_unspecialized, Any, (Any,), m)
        src = ccall(:jl_uncompress_ir, Any, (Any, Ptr{Cvoid}, Any), m, C_NULL, m.source)::Core.CodeInfo
        ci = ccall(:jl_get_method_uninferred, Any, (Any, Any, Csize_t, Csize_t, Any, Any),
                   mi, Any, 1, typemax(UInt), src.debuginfo, Core.svec())
        push!(sources, ci, src)
        push!(instances, ci)
    end
    return Core.svec(sources, instances)
end

function collect_fixture(worlds, trim, external_linkage, newmodules, modules, all, init_order, foreign)
    ccall(:jl_set_collect_and_infer_func, Cvoid, (Any,), original_hook)
    Core.Intrinsics.pointerset(cglobal(:jl_typeinf_world, UInt), original_world, 1, 1)
    names = (:body_limit_large, :body_limit_control)
    fixture_mode == "inferred" && return inferred(names)
    fixture_mode == "mixed" || return boxed!(Any[], Any[], names)
    code = inferred((:body_limit_large, :body_limit_caller))
    return boxed!(code[1], code[2], names)
end

ccall(:jl_set_collect_and_infer_func, Cvoid, (Any,), collect_fixture)
Core.Intrinsics.pointerset(cglobal(:jl_typeinf_world, UInt), ccall(:jl_get_world_counter, UInt, ()), 1, 1)
