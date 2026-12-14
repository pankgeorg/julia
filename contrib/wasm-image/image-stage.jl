# This file is a part of Julia. License is MIT: https://julialang.org/license

# Boot check of a WASI bootstrap stage image in a compiler-free command (cli/wasm-image.mk):
#     image-stage.jl lowered | kernel | compiler ROOTS COLLECTOR
const STAGE = Symbol(Core.ARGS[2])
const C = Base.Compiler
# Reports a failed check without Base.string, which these images do not define.
function check(ok::Bool, what::String)
    ok && return
    Core.println(Core.stderr, "check failed: ", what)
    throw(ErrorException("image check failed"))
end

check(ccall(:jl_get_LLVM_VERSION, UInt32, ()) == 0,
      "ccall(:jl_get_LLVM_VERSION, UInt32, ()) == 0")
world() = ccall(:jl_get_world_counter, UInt, ())
specialization(@nospecialize(tt)) = ccall(:jl_get_specialization1, Any, (Any, Csize_t), tt, world())::Core.MethodInstance

# A method of this program has no compiled code, so its entry is the interpreter's.
interpreted_probe() = 1
interpreted_probe()
const INTERPRETER = let ci = specialization(Tuple{typeof(interpreted_probe)}).cache
    getfield(ci, :invoke, :monotonic)
end
compiled(ci::Core.CodeInstance) = (p = getfield(ci, :invoke, :monotonic); p != C_NULL && p != INTERPRETER)
interpreted(ci::Core.CodeInstance) = getfield(ci, :invoke, :monotonic) == INTERPRETER

function foreach_entry(f, mi::Core.MethodInstance)
    ci = isdefined(mi, :cache) ? mi.cache : nothing
    while ci !== nothing
        f(ci)
        ci = isdefined(ci, :next) ? ci.next : nothing
    end
end

function root_name(mod::Module)
    while true
        mod === C && return :Compiler
        mod === Base && return :Base
        mod === Core && return :Core
        parent = ccall(:jl_module_parent, Any, (Any,), mod)::Module
        parent === mod && return :Main
        mod = parent
    end
end

# Code instances whose entry is compiled code or the interpreter, by module.
function census(label)
    names = (:Core, :Base, :Compiler)
    ncompiled = Int[0, 0, 0]; ninterpreted = Int[0, 0, 0]
    Base.visit(Core.methodtable) do m
        k = 0
        r = root_name(m.module)
        for i in 1:3
            names[i] === r && (k = i)
        end
        k == 0 && return true
        function count(ci)
            if compiled(ci)
                ncompiled[k] += 1
            elseif interpreted(ci)
                ninterpreted[k] += 1
                Core.println("stage census ", label, ": interpreted ", ci.def)
            end
        end
        specs = m.specializations
        if specs isa Core.SimpleVector
            for i in 1:length(specs)
                mi = specs[i]
                mi === nothing || foreach_entry(count, mi::Core.MethodInstance)
            end
        elseif specs isa Core.MethodInstance
            foreach_entry(count, specs)
        end
        isdefined(m, :unspecialized) && foreach_entry(count, m.unspecialized)
        return true
    end
    Core.print("stage census ", label, ":")
    for i in 1:3
        Core.print(" ", names[i], " ", ncompiled[i], " compiled, ", ninterpreted[i], " interpreted;")
    end
    Core.println()
    return ninterpreted
end

let total = 0
    for i = 1:10
        total += i
    end
    check(total == 55, "total == 55")
    check(isdefined(Base, :Compiler), "isdefined(Base, :Compiler)")
    Core.println("stage boot: ", STAGE, " image; sum of 1:10 = ", total, "; Base.Compiler present")
end
ccall(:jl_gc_collect, Cvoid, (Cint,), 1)
before = census("after a full GC")

# A boxed method: its unspecialized instance has compiled code, and the call runs no code of
# that method in the interpreter.
let m = C._methods_by_ftype(Tuple{typeof(C.widenconst), C.Const}, -1, world())[1].method
    check(C.widenconst(C.Const(1)) === Int, "C.widenconst(C.Const(1)) === Int")
    nboxed = 0
    foreach_entry(m.unspecialized) do ci
        compiled(ci) && (nboxed += 1)
    end
    ni = 0
    foreach_entry(specialization(Tuple{typeof(C.widenconst), C.Const})) do ci
        interpreted(ci) && (ni += 1)
    end
    check(nboxed > 0 && ni == 0, "widenconst(::Const) has a boxed entry and no interpreted one")
    Core.println("stage boot: widenconst(Const(1)) === Int; boxed entries ", nboxed, ", interpreted ", ni)
end

# A selected signature: the kernel and compiler images hold its inferred, compiled entry.
let tt = Tuple{typeof(length), Vector{Any}}
    check(length(Any[1, 2, 3]) == 3, "length(Any[1, 2, 3]) == 3")
    inferred = 0; source = false
    foreach_entry(specialization(tt)) do ci
        if ci.owner === nothing && compiled(ci) && ci.rettype === Int
            inferred += 1
            source |= isdefined(ci, :inferred) && (ci.inferred isa String || ci.inferred isa Core.CodeInfo)
        end
    end
    check((inferred > 0) == (STAGE !== :lowered),
          "(inferred > 0) == (STAGE !== :lowered)")
    Core.println("stage boot: length(::Vector{Any}): ", inferred, " inferred compiled entries; inferred source kept: ", source)
end

if STAGE === :compiler
    # Inference under a cache owner of its own reuses no result the image holds.
    function infer_fresh(owner::Symbol, mis)
        p = C.InferenceParams(; force_enable_inference = false, cache_owner = owner)
        interp = C.NativeInterpreter(world(); inf_params = p, codegen = IdDict{Core.CodeInstance,Core.CodeInfo}())
        t = time_ns()
        n = 0
        for mi in mis
            ci = C.typeinf_ext(interp, mi::Core.MethodInstance, C.SOURCE_MODE_GET_SOURCE)
            ci isa Core.CodeInstance && (n += 1)
        end
        return n, Float64(time_ns() - t) / 1e9
    end
    small(x::Int) = x < 2 ? x : small(x - 1) + small(x - 2)
    let mi = specialization(Tuple{typeof(small), Int})
        p = C.InferenceParams(; force_enable_inference = false, cache_owner = :image_check_small)
        interp = C.NativeInterpreter(world(); inf_params = p, codegen = IdDict{Core.CodeInstance,Core.CodeInfo}())
        ci = C.typeinf_ext(interp, mi, C.SOURCE_MODE_GET_SOURCE)
        check(ci.rettype === Int, "ci.rettype === Int")
        Core.println("stage boot: inferred small(::Int) under a fresh owner: ", ci.rettype)
    end
    roots = let
        Core.include(Main, Core.ARGS[4])
        rows = Core.include(Main, Core.ARGS[3])
        top = Any[]
        for i in 1:32
            push!(top, rows[i])
        end
        WasmImageCollect.specializations(WasmImageCollect.selected_methods(top), world())
    end
    for pass in 1:2
        n, s = infer_fresh(pass == 1 ? :image_check_1 : :image_check_2, roots)
        Core.println("stage boot: top 32 roots under a fresh owner, pass ", pass, ": ", n, " of ", length(roots),
                     " specializations inferred in ", s, " s")
    end
    after = census("after inference")
    check(after[3] == before[3], "after[3] == before[3]")
    Core.println("stage boot: inference ran no Compiler code in the interpreter")
end
Core.println("stage boot: ok")
