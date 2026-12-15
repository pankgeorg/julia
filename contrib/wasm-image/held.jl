# This file is a part of Julia. License is MIT: https://julialang.org/license

# The specializations a stage's program ran, as roots for the stage's collector (WasmImageCollect).
#
# An image's output compiles the specializations its build ran: a native build compiles each one
# when it is first called and Compiler.collect_and_infer_code takes every specialization whose
# cache holds compiled code (enqueue_specialization!). A stage producer runs without a JIT and
# under --compile=min, so a call creates the specialization and runs the boxed entry (or the
# interpreter) and leaves nothing in its cache; `precompile` only flags it. The specializations
# the image holds without compiled code valid in the latest of `worlds` are therefore those its
# program called or asked for (its own code, the precompile workloads of the libraries it loads,
# their `precompile` directives) and that no earlier stage compiled. A specialization of a method
# not visible in the latest of `worlds` (deleted or replaced, as Base deletes the bootstrap `Pair`
# constructor) is not one: the image holds no entry for it. One of a method defined after an
# earlier world of `worlds` (a library loaded by this stage) is; the collector infers it for the
# worlds in which its method is visible.
function held_specializations(worlds::Vector{UInt})
    latest = worlds[end]
    now = UInt[latest]
    roots = Any[]
    foreach_method() do m
        isdefined(m, :source) || return
        ccall(:jl_method_is_macro, Cint, (Any,), m) == 0 || return
        method_visible(m, latest) || return
        unspecialized = isdefined(m, :unspecialized) ? m.unspecialized : nothing
        foreach_specialization(m) do mi
            mi === unspecialized && return
            compiled_in(mi, latest) && return
            mi = Compiler.process_method_instance_for_compilation(mi, latest)
            mi === nothing || compiled_in(mi, latest) || !visible(mi, now) || push!(roots, mi)
        end
    end
    return roots
end

# Whether `mi` has a global entry valid in `world` that holds compiled code or a constant result.
function compiled_in(mi::Core.MethodInstance, world::UInt)
    ci = isdefined(mi, :cache) ? mi.cache : nothing
    while ci !== nothing
        ci::Core.CodeInstance
        if ci.owner === nothing && ci.min_world <= world <= ci.max_world
            p = getfield(ci, :invoke, :monotonic)
            p != C_NULL && p != INTERPRETER && return true
        end
        ci = isdefined(ci, :next) ? ci.next : nothing
    end
    return false
end
