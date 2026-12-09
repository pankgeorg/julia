# This file is a part of Julia. License is MIT: https://julialang.org/license

@assert ccall(:jl_get_LLVM_VERSION, UInt32, ()) == 0
@assert ccall(:usleep, Cint, (UInt32,), UInt32(0)) == 0
let usleep = cglobal(:usleep)
    @assert ccall(usleep, Cint, (UInt32,), UInt32(0)) == 0
end
@assert cglobal(:strptime) != C_NULL
@assert cglobal(:mktime) != C_NULL
@assert cglobal(:environ, Ptr{Ptr{UInt8}}) != C_NULL
Core.println("seed boot: named and pointer FFI calls and symbol lookups passed")
ccall(:jl_gc_collect, Cvoid, (Cint,), 1)
Core.println("seed boot: full GC complete in the compiler-free command")
@assert isdefined(Base, :Compiler)
let instances = Base.RefValue(0), inferred = Base.RefValue(0)
    function count_instances(mi)
        ci = isdefined(mi, :cache) ? mi.cache : nothing
        while ci !== nothing
            instances[] += 1
            if isdefined(ci, :inferred) && (ci.inferred isa String || ci.inferred isa Core.CodeInfo)
                inferred[] += 1
            end
            ci = isdefined(ci, :next) ? ci.next : nothing
        end
    end
    Base.visit(Core.methodtable) do m
        specs = m.specializations
        if specs isa Core.SimpleVector
            for i = 1:length(specs)
                mi = specs[i]
                mi === nothing || count_instances(mi)
            end
        elseif specs isa Core.MethodInstance
            count_instances(specs)
        end
        return true
    end
    Core.println("seed: ", instances[], " code instances, ", inferred[], " with inferred source")
    @assert instances[] > 0
    @assert inferred[] == 0
end

let total = 0
    for i = 1:10
        total += i
    end
    @assert total == 55
    Core.println("seed boot: sum of 1:10 = ", total, "; Base.Compiler present: true")
end
