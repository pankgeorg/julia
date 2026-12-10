# This file is a part of Julia. License is MIT: https://julialang.org/license

# Which entry of a method instance a call runs in a given world, and whether that entry runs
# optimized code through the specialized calling convention.

const FPTR_UNCOMPILED = (unsafe_load(cglobal(:jl_fptr_interpret_call_addr, Ptr{Cvoid})),
                         unsafe_load(cglobal(:jl_fptr_wait_for_compiled_addr, Ptr{Cvoid})))
const FPTR_BOXED = (unsafe_load(cglobal(:jl_fptr_args_addr, Ptr{Cvoid})),
                    unsafe_load(cglobal(:jl_fptr_sparam_addr, Ptr{Cvoid})),
                    unsafe_load(cglobal(:jl_fptr_const_return_addr, Ptr{Cvoid})))
const CI_SPECPTR_SPECIALIZED = 0x01 # JL_CI_FLAGS_SPECPTR_SPECIALIZED (src/julia.h)

# The entry dispatch selects (jl_method_compiled_callptr, src/gf.c): the first entry of the
# native interpreter valid in `world` that has a call pointer.
function dispatched_entry(mi::Core.MethodInstance, world::UInt)
    ci = isdefined(mi, :cache) ? mi.cache : nothing
    while ci !== nothing
        if ci.owner === nothing && ci.min_world <= world <= ci.max_world &&
                getfield(ci, :invoke, :acquire) != C_NULL
            return ci
        end
        ci = isdefined(ci, :next) ? ci.next : nothing
    end
    return nothing
end

# Why `ci` does not run compiled code with its inferred source (and, when `specialized`, through
# its specialized signature), or `nothing` when it does.
function entry_defect(ci::Core.CodeInstance; specialized::Bool)
    src = isdefined(ci, :inferred) ? ci.inferred : nothing
    src isa String || src isa Core.CodeInfo || return "no inferred source"
    invoke = getfield(ci, :invoke, :acquire)
    invoke in FPTR_UNCOMPILED && return "not compiled"
    specialized || return nothing
    invoke in FPTR_BOXED && return "boxed call pointer"
    getfield(ci, :specptr, :acquire) == C_NULL && return "no specialized code"
    getfield(ci, :flags, :monotonic) & CI_SPECPTR_SPECIALIZED == 0 && return "boxed specialized code"
    return nothing
end

# The entry a call of `sig` runs in `world` and its defect (`nothing` when there is none).
function dispatch_defect(@nospecialize(sig), world::UInt; specialized::Bool)
    mi = ccall(:jl_get_compile_hint_specialization, Any, (Any, Csize_t), sig, world)
    mi isa Core.MethodInstance && mi.specTypes === sig || return (nothing, "no specialization")
    ci = dispatched_entry(mi, world)
    ci === nothing && return (nothing, "no callable entry")
    return (ci, entry_defect(ci; specialized))
end
