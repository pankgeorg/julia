# This file is a part of Julia. License is MIT: https://julialang.org/license

# Run as a script by check-jit-repl.sh: julia --compile=POLICY script.jl PROFILE POLICY
# PROFILE is "compiler" (the run-time compiler is linked) or "lean". Each function below is
# new, so the image brought none of its code: what runs it is what the policy decided.
include(joinpath(@__DIR__, "jitstats.jl"))
using .JITStats: how, stats

const profile = ARGS[1]
const policy = ARGS[2]
const compiler = profile == "compiler"
const before = stats()
# What a function that is not a loop runs as after `n` calls, under this policy.
function expected(n)
    compiler || return :interpreted
    policy == "all" && return :compiled
    policy == "yes" && return n >= 30 ? :compiled : :interpreted
    return :interpreted
end
# ... and a function with a loop, after its first call.
loop_expected() = compiler && policy in ("yes", "all") ? :compiled : :interpreted

failures = 0
function check(what, got, want)
    ok = got == want
    ok || (global failures += 1)
    println(ok ? "ok   " : "FAIL ", what, ": ", got, ok ? "" : " (expected $want)")
end

# define, call, redefine, call
f(x) = x + 1
s = 0
for i in 1:29
    global s += f(i)
end
check("f(x) = x + 1, sum of 29 calls", s, 464)
check("f after 29 calls", how(f, (Int,)), expected(29))
check("f(30), the 30th call", f(30), 31)
check("f after 30 calls", how(f, (Int,)), expected(30))
f(x) = x + 2
check("f redefined, first call", f(1), 3)
check("redefined f after 1 call", how(f, (Int,)), expected(1))
for i in 1:29
    f(i)
end
check("redefined f(41) after 30 calls", f(41), 43)
check("redefined f after 31 calls", how(f, (Int,)), expected(31))

# a generic function: one specialization per argument type
twice(x) = x + x
for (x, y) in ((3, 6), (1.5, 3.0), (Int32(4), Int32(8)), (big(2)^70, big(2)^71))
    local r
    for i in 1:30
        r = twice(x)
    end
    check("twice($(typeof(x))) after 30 calls", (r, how(twice, (typeof(x),))), (y, expected(30)))
end
# Checked Int64 multiplication needs compiler-rt's __multi3 at wasm64, which installed code
# cannot import yet: the request fails and the method stays interpreted, with the same result.
for i in 1:30
    twice(1 // 3)
end
check("twice(Rational{Int64}) after 30 calls", twice(1 // 3), 2 // 3)
println("note twice(Rational{Int64}) runs ", how(twice, (Rational{Int},)))
function total(xs)
    t = zero(eltype(xs))
    for x in xs
        t += x
    end
    return t
end
check("total(Vector{Int})", total([1, 2, 3]), 6)
check("total(Vector{Float64})", total([0.5, 0.25]), 0.75)
check("total(NTuple{3,Int})", total((1, 2, 3)), 6)
check("total(Vector{Int}) after its first call", how(total, (Vector{Int},)), loop_expected())
check("total(Vector{Float64}) after its first call", how(total, (Vector{Float64},)), loop_expected())

# a loop compiled on its first call, timed cold and warm
function sumsq(n)
    s = 0.0
    for i in 1:n
        s += sqrt(Float64(i))
    end
    return s
end
t0 = time_ns()
r = sumsq(10^6)
t1 = time_ns()
sumsq(10^6)
t2 = time_ns()
check("sumsq(10^6)", r, 6.666671664588418e8)
check("sumsq after its first call", how(sumsq, (Int,)), loop_expected())
println("TIMING sumsq first_ms=", (t1 - t0) / 1e6, " warm_ms=", (t2 - t1) / 1e6)

# exceptions through promoted code
inner(x) = x > 0 ? error("boom") : x
for i in 1:30
    inner(-i)
end
outer(x) = inner(x) + 1
caught = try
    outer(1)
    nothing
catch e
    e
end
check("error from outer(1)", caught isa ErrorException && caught.msg == "boom", true)
check("inner after 30 calls", how(inner, (Int,)), expected(30))

after = stats()
if compiler
    d(k) = getfield(after, k) - getfield(before, k)
    println("STATS requests=", d(:requests), " promotions=", d(:promotions),
        " promoted_calls=", d(:promoted_calls), " threshold=", d(:threshold), " loop=", d(:loop),
        " force=", d(:force), " never=", d(:never), " deferred_stack=", d(:deferred_stack),
        " request_ms=", round(d(:request_ms), digits = 1), " disabled=", after.disabled)
    if policy in ("no", "min")
        check("requests under $policy", d(:requests), 0)
    else
        check("promotions under $policy are at least 10", d(:promotions) >= 10, true)
        check("installed bodies ran (promoted_calls > 0)", d(:promoted_calls) > 0, true)
        println("note failed requests: ", d(:requests) - d(:promotions))
    end
else
    check("no statistics without the compiler", after, nothing)
end
println(failures == 0 ? "script: pass" : "script: FAIL $failures")
exit(failures == 0 ? 0 : 1)
