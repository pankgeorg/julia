# This file is a part of Julia. License is MIT: https://julialang.org/license

# Run by check-jit-precompile.sh in each phase, with the fixture environment active:
#   julia [options] probe.jl JITSTATS_JL
# Loads PCMid and PCWeak (and so PCLeaf and the extension), says where each came from and
# whether its code was inferred before the first call, then uses it.
include(ARGS[1])
using .JITStats: stats, how

# :inferred when a code instance of the specialization holds inferred code, :uninferred when
# one exists without it, :none when there is none.
function cached_code(f, types::Tuple)
    sig = Tuple{Core.Typeof(f), types...}
    m = which(f, types)
    specs = m.specializations
    state = :none
    for mi in (specs isa Core.SimpleVector ? specs : (specs,))
        mi isa Core.MethodInstance && mi.specTypes == sig || continue
        ci = isdefined(mi, :cache) ? mi.cache : nothing
        while ci !== nothing
            isdefined(ci, :inferred) && ci.inferred !== nothing && return :inferred
            state = :uninferred
            ci = isdefined(ci, :next) ? ci.next : nothing
        end
    end
    return state
end

origin(m::Module) = (o = get(Base.pkgorigins, Base.PkgId(m), nothing); o === nothing ? nothing : o.cachepath)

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
fails = String[]
check(ok, what) = ok || push!(fails, what)

t2 = time_ns()
r = PCMid.total(10^6)
t3 = time_ns()
r2 = PCMid.total(10^6)
t4 = time_ns()
println("CALL total first_ms=", ms(t3 - t2), " warm_ms=", ms(t4 - t3), " how_total=", how(PCMid.total, (Int,)),
    " how_sumsq=", how(PCMid.PCLeaf.sumsq, (Int,)))
check(r == r2 == 333333833333500006, "total(10^6)")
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
