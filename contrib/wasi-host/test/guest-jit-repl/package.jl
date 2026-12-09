# This file is a part of Julia. License is MIT: https://julialang.org/license

# Run by check-jit-repl.sh with the environment it writes (MsgPack from a depot):
#   julia --compiled-modules=no --project=ENV package.jl PROFILE
# Loads the package from source, then uses it until its functions are compiled.
include(joinpath(@__DIR__, "jitstats.jl"))
using .JITStats: stats, census

const compiler = ARGS[1] == "compiler"
const before = stats()
t0 = time_ns()
using MsgPack
t1 = time_ns()
const loaded = stats()
value = Dict("a" => [1, 2, 3], "b" => 1.5, "c" => "text", "d" => [true, false])
bytes = MsgPack.pack(value)
back = MsgPack.unpack(bytes)
t2 = time_ns()
ok = back == value
for i in 1:100
    global ok &= MsgPack.unpack(MsgPack.pack(value)) == value
end
t3 = time_ns()
for i in 1:100
    global ok &= MsgPack.unpack(MsgPack.pack(value)) == value
end
t4 = time_ns()
after = stats()
c = census(MsgPack)
println("TIMING package load_ms=", (t1 - t0) / 1e6, " first_use_ms=", (t2 - t1) / 1e6,
    " next100_ms=", (t3 - t2) / 1e6, " warm100_ms=", (t4 - t3) / 1e6)
println("CENSUS MsgPack compiled=", c.compiled, " interpreted=", c.interpreted)
failures = ok ? 0 : 1
ok || println("FAIL round trip")
if compiler
    println("STATS load requests=", loaded.requests - before.requests,
        " use requests=", after.requests - loaded.requests,
        " promotions=", after.promotions - before.promotions,
        " promoted_calls=", after.promoted_calls - loaded.promoted_calls,
        " request_ms=", round(after.request_ms - before.request_ms, digits = 1))
    if c.compiled == 0 || after.promoted_calls == loaded.promoted_calls
        println("FAIL no compiled MsgPack code ran")
        failures += 1
    end
else
    c.compiled == 0 || (println("FAIL compiled MsgPack code without a compiler"); failures += 1)
end
println(failures == 0 ? "package: pass" : "package: FAIL")
exit(failures)
