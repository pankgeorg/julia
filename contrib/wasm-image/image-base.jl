# This file is a part of Julia. License is MIT: https://julialang.org/license

# Boot check of the WASI Base stage image in a compiler-free command (cli/wasm-image.mk):
#     image-base.jl STDLIB ROOTS
# The command runs as installed in the build's bin directory, so STDLIB is where it finds the
# standard libraries. ROOTS lists the frontend signatures the image compiles.
const C = Base.Compiler
check(ok::Bool, what::String) = ok || error("image check failed: ", what)

check(ccall(:jl_get_LLVM_VERSION, UInt32, ()) == 0, "the command has no compiler")

# Base.__init__ ran at boot: it sets the installation's paths that the image build cleared.
println("base boot: Sys.BINDIR = ", Sys.BINDIR, "; Sys.STDLIB = ", Sys.STDLIB)
check(Sys.STDLIB == normpath(ARGS[1]), "Sys.STDLIB is the build's standard library directory")
check(isdir(Sys.STDLIB), "isdir(Sys.STDLIB)")
check("@stdlib" in LOAD_PATH, "\"@stdlib\" in LOAD_PATH")
check(!isempty(DEPOT_PATH), "!isempty(DEPOT_PATH)")
check(Base.JuliaLowering isa Module && Base.JuliaSyntax isa Module, "the frontend packages are in Base")
println("base boot: LOAD_PATH = ", LOAD_PATH)

latest() = Base.get_world_counter()
compiler_world() = unsafe_load(cglobal(:jl_typeinf_world, UInt))
interpreted_probe() = 1
interpreted_probe()
const INTERPRETER = getfield(Base.method_instance(interpreted_probe, ()).cache, :invoke, :monotonic)
compiled(ci::Core.CodeInstance) = (p = getfield(ci, :invoke, :monotonic); p != C_NULL && p != INTERPRETER)
interpreted(ci::Core.CodeInstance) = getfield(ci, :invoke, :monotonic) == INTERPRETER
valid_at(ci::Core.CodeInstance, world::UInt) = ci.min_world <= world <= ci.max_world

function foreach_entry(f, mi::Core.MethodInstance)
    ci = isdefined(mi, :cache) ? mi.cache : nothing
    while ci !== nothing
        f(ci)
        ci = isdefined(ci, :next) ? ci.next : nothing
    end
end
function foreach_specialization(f, m::Method)
    specs = m.specializations
    if specs isa Core.SimpleVector
        for mi in specs
            mi === nothing || f(mi::Core.MethodInstance)
        end
    elseif specs isa Core.MethodInstance
        f(specs)
    end
end
in_compiler(m::Method) = (mod = m.module; while mod !== C && parentmodule(mod) !== mod; mod = parentmodule(mod); end; mod === C)

function inferred_compiled(mi::Core.MethodInstance, world::UInt)
    n = 0
    foreach_entry(mi) do ci
        ci.owner === nothing && compiled(ci) && valid_at(ci, world) && (n += 1)
    end
    return n
end

# Instances of the Compiler's code that ran in the interpreter.
function compiler_interpreted()
    found = Any[]
    Base.visit(Core.methodtable) do m
        in_compiler(m) || return true
        foreach_specialization(m) do mi
            foreach_entry(mi) do ci
                interpreted(ci) && push!(found, mi)
            end
        end
        return true
    end
    return found
end

println("base boot: compiler world ", compiler_world(), ", latest world ", latest())
before = compiler_interpreted()
g(x) = x + 1
t = @elapsed rts = Base.return_types(g, (Int,))
println("base boot: Base.return_types(g, (Int,)) = ", rts, " in ", t, " s on a fresh boot")
check(rts == Any[Int], "Base.return_types(g, (Int,)) == [Int]")
t2 = @elapsed rts2 = Base.return_types(sum, (Vector{Float64},))
println("base boot: Base.return_types(sum, (Vector{Float64},)) = ", rts2, " in ", t2, " s")
check(rts2 == Any[Float64], "Base.return_types(sum, (Vector{Float64},)) == [Float64]")
after = compiler_interpreted()
for mi in after
    mi in before || println("base boot: Compiler code ran interpreted: ", mi)
end
check(length(after) == length(before), "inference ran no Compiler code in the interpreter")
check(t < 1.0, "the first inference took under a second")

# The generated-function path lowers the generator's body with the frontend (jl_lower).
t3 = @elapsed rts3 = Base.return_types(ntuple, (Returns{Bool}, Val{1}))
println("base boot: Base.return_types(ntuple, (Returns{Bool}, Val{1})) = ", rts3, " in ", t3, " s")
check(rts3 == Any[Tuple{Bool}], "Base.return_types(ntuple, (Returns{Bool}, Val{1})) == [Tuple{Bool}]")
check(t3 < 1.0, "the generated-function query took under a second")

# A cold query of a loop over a vector, reported only.
cg_inc(x) = x + 1
function cg_sum(v)
    s = zero(eltype(v))
    for x in v
        s += cg_inc(x)
    end
    return s
end
t4 = @elapsed rt4 = C.return_type(cg_sum, Tuple{Vector{Float64}})
println("base boot: Compiler.return_type(cg_sum, Tuple{Vector{Float64}}) = ", rt4, " in ", t4, " s cold")

# In the compiler's world and the latest, a call of each of the compiler's entry points for the
# native interpreter runs optimized code with its inferred source through its specialized
# signature; the entry checked is the one dispatch selects in that world.
include("image-dispatch.jl")
let sig = Tuple{typeof(Base.FastMath.pow_fast), Float64, Int32}
    ci, defect = dispatch_defect(sig, latest(); specialized=true)
    check(defect === nothing && C.ci_from_image(ci), "named llvm.powi has an image specialization")
    check(Base.FastMath.pow_fast(2.0, Int32(5)) == 32.0, "named llvm.powi after reload")
end

const NI = C.NativeInterpreter
for world in (compiler_world(), latest())
    for sig in (Tuple{typeof(C.typeinf), NI, C.InferenceState{NI}},
                Tuple{typeof(C.typeinf_local), NI, C.InferenceState{NI}, C.CurrentState},
                Tuple{typeof(C.typeinf_ext), NI, Core.MethodInstance, UInt8})
        ci, defect = dispatch_defect(sig, world; specialized=true)
        println("base boot: ", sig, " in world ", world, " dispatches to ",
                ci === nothing ? "nothing" : "the entry for worlds $(ci.min_world):$(ci.max_world)",
                ": ", something(defect, "optimized, specialized"))
        check(defect === nothing, "$sig dispatches to optimized specialized code in world $world")
    end
    for f in (C.typeinf_ext_toplevel, C.typeinf_edge, C.abstract_call_gf_by_type, C.optimize)
        n = 0
        for m in methods(f)
            foreach_specialization(mi -> (n += inferred_compiled(mi, world)), m)
        end
        println("base boot: ", f, ": ", n, " inferred compiled entries in world ", world)
        check(n > 0, "$f has inferred compiled code in world $world")
    end

    let n = 0, nspec = 0, missing = String[]
        for line in eachline(ARGS[2])
            isempty(line) && continue
            sig = Core.eval(Main, Meta.parse(line))
            ci, defect = dispatch_defect(sig, world; specialized=false)
            if defect === nothing
                n += 1
                entry_defect(ci; specialized=true) === nothing && (nspec += 1)
            else
                push!(missing, "$line ($defect)")
            end
        end
        foreach(l -> println("base boot: frontend root without compiled code: ", l), missing)
        println("base boot: ", n, " frontend roots dispatch to compiled code with source in world ", world,
                ", ", nspec, " of them specialized")
        check(isempty(missing), "every frontend root has optimized code in world $world")
    end
end
println("base boot: ok")
