# This file is a part of Julia. License is MIT: https://julialang.org/license

# Emit with a runtime-codegen seed, --compile=min, --output-unopt-bc and --output-ji.
# Pass the collector directory (with trailing slash) and "min". Relink the output
# with the same runtime for "control", "no" (--compile=no) and "inc"
# (--output-incremental=yes). Each probes a specialization absent from the image.
@assert ccall(:jl_generating_output, Cint, ()) != 0 "expected output generation"
if Core.ARGS[3] !== "min"
    let
        refused = try
            @assert Base.RequiredFixture.late(Int32(40), true) == 41 "incorrect control result"
            false
        catch e
            Core.println("required refused: ", e)
            e isa ErrorException && e.msg === "`llvmcall` requires the compiler" || rethrow()
            true
        end
        @assert refused == (Core.ARGS[3] !== "control") "unexpected compiler policy"
    end
    ccall(:jl_exit, Cvoid, (Cint,), 74)
end

const dir = Core.ARGS[2]
Core.include(Main, Base.strcat(dir, "collector.jl"))
const W = WasmImageCollect
Core.include(W, Base.strcat(dir, "base.jl"))
Core.include(W, Base.strcat(dir, "held.jl"))
ccall(:jl_set_type_infer_preserve_ir, Cvoid, (Int8,), 1)

Core.eval(Base, :(module RequiredFixture
    addone(x) = x + Int32(1)
    late(x, tag) = Base.llvmcall("ret i32 %0", Int32, Tuple{Int32}, addone(x))
    plain(x) = x + Int32(2)
    apply(f, x) = f(x)
end))
const F = Base.RequiredFixture
world() = ccall(:jl_get_world_counter, UInt, ())
specialization(@nospecialize(tt)) = ccall(:jl_get_specialization1, Any, (Any, UInt), tt, world())::Core.MethodInstance
entry(ci) = getfield(ci, :invoke, :monotonic)

@assert F.late(Int32(40), nothing) == 41 "late call"
const target = specialization(Tuple{typeof(F.late),Int32,Nothing})
Core.println("late worlds: ", W.INPUT_COMPILER_WORLD, " ", target.cache.min_world, " ", world())
@assert W.INPUT_COMPILER_WORLD < target.cache.min_world <= world() <= target.cache.max_world "expected a late specialization"
@assert entry(target.cache) != C_NULL && entry(target.cache) != W.INTERPRETER "expected a live compiled entry"
@assert !Base.Compiler.ci_from_image(target.cache) "already in image"

const explicit_ci = let mi = specialization(Tuple{typeof(F.plain),Int32})
    ci = Base.Compiler.typeinf_ext_toplevel(mi, world(), Base.Compiler.SOURCE_MODE_ABI, Base.Compiler.TRIM_NO)
    @assert ci.owner === nothing && entry(ci) == C_NULL "expected an uncompiled native CI"
    @assert Core.invoke(F.plain, ci, Int32(40)) == 42 "explicit invoke"
    for i in 1:32
        @assert F.plain(Int32(i)) == i + 2 "interpreted call"
    end
    ci
end
Core.println("explicit compiled: ", entry(explicit_ci) != C_NULL)

macro opaque(ex)
    esc(Expr(:opaque_closure, nothing, nothing, nothing, true, ex))
end
const saved = @opaque (x::Int32) -> F.late(x, nothing)
const direct = @opaque (x::Int32) -> Base.llvmcall("ret i32 %0", Int32, Tuple{Int32}, x)
const wrapped = (Int32(1), saved)
const nested = [wrapped, wrapped]
Core.println("opaque compiled: ", direct.specptr != C_NULL)
Core.println("nested bytes: ", sizeof(typeof(nested[1])))
@assert F.apply(saved, Int32(41)) == 42 "closure call failed"
const caller = specialization(Tuple{typeof(F.apply),typeof(saved),Int32})

function collect_required(worlds, args...)
    latest = worlds[end]
    targets = UInt[W.INPUT_COMPILER_WORLD, latest]
    @assert !W.visible(target, targets) "visible in input world"
    held = W.held_specializations(targets)
    Core.println("late held: ", target in held)
    target in held && caller in held || W.fail("missing held specialization")
    entry(explicit_ci) == C_NULL || W.fail("explicit request compiled an interpretable body")
    direct.specptr == C_NULL && direct.invoke == saved.invoke || W.fail("compiled opaque closure")
    roots = Any[mi for mi in held if mi === target || mi === caller]
    pairs, cis = W.infer(roots, UInt[latest], 2, W.INPUT_COMPILER_WORLD)
    for mi in roots
        any(ci -> ci isa Core.CodeInstance && Base.get_ci_mi(ci) === mi &&
                  ci.min_world <= latest <= ci.max_world, pairs) || W.fail("missing emitted specialization")
    end
    W.restore()
    Core.println("late and caller emitted, cache entries: ", length(cis))
    return Core.svec(pairs, cis)
end

W.install_collector(collect_required, true)
