# This file is a part of Julia. License is MIT: https://julialang.org/license

# What the run-time compiler did in this process, read from the tiering policy's statistics
# (src/wasm-jit-tier.h), and how a method's specializations run now. A command without the
# compiler has no statistics: `stats()` is `nothing` there.
module JITStats

const STATUS = 14     # first index of `statuses` in jl_wasm_tier_stats_t
const IMAGE = 56      # index of `image`
const DISABLED = 57   # index of `disabled`

function stats()
    p = try
        cglobal(:jl_wasm_tier_stats, UInt64)
    catch
        return nothing
    end
    at(i) = Int(unsafe_load(p, i + 1))
    return (; entries = at(0), counters = at(3), requests = at(8), promotions = at(9),
        threshold = at(10), loop = at(11), required = at(12), force = at(13),
        ok = at(STATUS), never = at(46), refused_size = at(48), refused_budget = at(49),
        deferred_stack = at(50), promoted_calls = at(51), caught = at(53),
        request_ms = unsafe_load(p, 55) / 1e6, max_request_ms = unsafe_load(p, 56) / 1e6, image = at(IMAGE),
        disabled = unsafe_load(Ptr{Int32}(p + 8 * DISABLED)))
end

# The interpreter entry on which the policy asks for a method's code under --compile=yes
# (jl_wasm_tier_config_t's first field), or `nothing` without the compiler.
function threshold()
    p = try
        cglobal(:jl_wasm_tier_config, UInt32)
    catch
        return nothing
    end
    return max(Int(unsafe_load(p)), 1)
end

# The entry of the interpreter: a CodeInstance whose `invoke` is this runs interpreted.
interpreter() = unsafe_load(cglobal(:jl_fptr_interpret_call_addr, Ptr{Cvoid}))

# How the specialization of `f` for `types` runs: :compiled when one of its code instances has
# an installed entry other than the interpreter's, :interpreted when one has the interpreter's,
# :none when none has an entry yet.
function how(f, types::Tuple)
    sig = Tuple{Core.Typeof(f), types...}
    m = which(f, types)
    specs = m.specializations
    mis = specs isa Core.SimpleVector ? specs : (specs,)
    state = :none
    interp = interpreter()
    for mi in mis
        mi isa Core.MethodInstance || continue
        mi.specTypes == sig || continue
        ci = isdefined(mi, :cache) ? mi.cache : nothing
        while ci !== nothing
            invoke = getfield(ci, :invoke, :monotonic)
            if invoke != C_NULL && invoke != interp
                return :compiled
            elseif invoke == interp
                state = :interpreted
            end
            ci = isdefined(ci, :next) ? ci.next : nothing
        end
    end
    return state
end

# How many specializations of the methods `mod` defines have compiled and interpreted entries.
function census(mod::Module)
    interp = interpreter()
    compiled = interpreted = 0
    Base.visit(Core.methodtable) do m
        if m.module === mod
            specs = m.specializations
            for mi in (specs isa Core.SimpleVector ? specs : (specs,))
                mi isa Core.MethodInstance || continue
                ci = isdefined(mi, :cache) ? mi.cache : nothing
                c = i = false
                while ci !== nothing
                    invoke = getfield(ci, :invoke, :monotonic)
                    if invoke == interp
                        i = true
                    elseif invoke != C_NULL
                        c = true
                    end
                    ci = isdefined(ci, :next) ? ci.next : nothing
                end
                compiled += c
                interpreted += i && !c
            end
        end
        return true
    end
    return (; compiled, interpreted)
end

report(io::IO = stdout) = println(io, "JITSTATS ", stats())

end
