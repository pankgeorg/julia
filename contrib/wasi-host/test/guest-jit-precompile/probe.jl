# This file is a part of Julia. License is MIT: https://julialang.org/license

# Run by check-jit-precompile.sh in each phase, with the fixture environment active:
#   julia [options] probe.jl JITSTATS_JL
# Loads PCMid and PCWeak (and so PCLeaf and the extension), says where each came from and
# whether its code was inferred before the first call, then uses it.
include(ARGS[1])
using .JITStats: stats, how

# Whether a code instance can be compiled without inferring again: it is the native cache's,
# valid in this world, and holds IR (a CodeInfo, or one compressed to a String). An entry
# whose IR was dropped holds only its inlining cost, a UInt8, in `inferred`.
reusable(owner, inferred, min_world, max_world, world = Base.get_world_counter()) =
    owner === nothing && (inferred isa Core.CodeInfo || inferred isa String) && min_world <= world <= max_world
reusable(ci::Core.CodeInstance) =
    reusable(ci.owner, isdefined(ci, :inferred) ? ci.inferred : nothing, ci.min_world, ci.max_world)

# :inferred when a code instance of the specialization is reusable, :uninferred when one
# exists that is not, :none when there is none.
function cached_code(f, types::Tuple)
    sig = Tuple{Core.Typeof(f), types...}
    m = which(f, types)
    specs = m.specializations
    state = :none
    for mi in (specs isa Core.SimpleVector ? specs : (specs,))
        mi isa Core.MethodInstance && mi.specTypes == sig || continue
        ci = isdefined(mi, :cache) ? mi.cache : nothing
        while ci !== nothing
            reusable(ci) && return :inferred
            state = :uninferred
            ci = isdefined(ci, :next) ? ci.next : nothing
        end
    end
    return state
end

# Infers a specialization into the native cache and returns its entry. At run time on a
# command that interprets first, precompile leaves only an interpreter entry.
function infer_code(f, types::Tuple)
    C = Base.Compiler
    mi = Base.specialize_method(Base._which(Tuple{Core.Typeof(f), types...}))
    return C.typeinf_ext(C.NativeInterpreter(), mi, C.SOURCE_MODE_GET_SOURCE)
end

origin(m::Module) = (o = get(Base.pkgorigins, Base.PkgId(m), nothing); o === nothing ? nothing : o.cachepath)

fails = String[]
check(ok, what) = ok || push!(fails, what)

# The rule itself: a metadata-only entry and an entry of a past world are not reusable.
check(!reusable(nothing, UInt8(40), UInt(1), typemax(UInt)), "metadata-only entry rejected")
check(!reusable(nothing, nothing, UInt(1), typemax(UInt)), "entry without IR rejected")
callee(x::Int) = x + 1
caller(x::Int) = callee(x) + 1
old = infer_code(caller, (Int,))
check(old isa Core.CodeInstance && reusable(old), "inferred entry accepted")
callee(x::Int) = x + 2  # ends the validity of caller's entry through its edge to callee
check(old isa Core.CodeInstance && !reusable(old), "entry of a past world rejected")
println("SELFTEST reusable: ", isempty(fails) ? "pass" : join(fails, "; "))

ms(t) = round(t / 1e6, digits = 1)
s0 = stats()
t0 = time_ns()
using PCMid, PCWeak
t1 = time_ns()
s1 = stats()
ext = Base.get_extension(PCMid, :PCMidWeakExt)
for m in (PCMid.PCLeaf, PCMid, PCWeak, ext)
    m === nothing && continue
    println("ORIGIN ", nameof(m), " cache=", something(origin(m), "none"))
end
println("LOAD ms=", ms(t1 - t0))
println("BEFORE sumsq=", cached_code(PCMid.PCLeaf.sumsq, (Int,)), " total=", cached_code(PCMid.total, (Int,)),
    " tuplesum=", cached_code(PCMid.tuplesum, (NTuple{3, Int},)))

t2 = time_ns()
r = PCMid.total(1000)
t3 = time_ns()
how_first = how(PCMid.PCLeaf.sumsq, (Int,))
t4 = time_ns()
r2 = PCMid.total(1000)
t5 = time_ns()
println("CALL total first_ms=", ms(t3 - t2), " warm_ms=", ms(t5 - t4), " how_total=", how(PCMid.total, (Int,)),
    " how_sumsq_first=", how_first)
println("TOTAL ", r)
check(r == r2, "total(1000) repeats")
check(PCMid.tuplesum((1, 2, 3)) == 6, "generated function")
check(PCMid.INIT_COUNT[] == 1, "__init__ ran once (count $(PCMid.INIT_COUNT[]))")
check(PCMid.INIT_PID[] == getpid(), "__init__ ran in this process")
check(ext !== nothing && PCMid.weakhook(PCWeak.W(5)) == "extension 5", "extension")
check(PCMid.weakhook(1) == "no extension", "fallback method")
println("TAG ", PCMid.PCLeaf.TAG)
s2 = stats()
if s2 !== nothing
    println("STATS load_requests=", s1.requests - s0.requests, " use_requests=", s2.requests - s1.requests,
        " request_ms=", round(s2.request_ms - s0.request_ms, digits = 1), " image=", s2.image)
end
println(isempty(fails) ? "probe: pass" : "probe: FAIL " * join(fails, "; "))
exit(isempty(fails) ? 0 : 1)
