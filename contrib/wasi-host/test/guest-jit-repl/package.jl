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
# Packing a Probe records the stack. It is defined before the first use, so compiling the round
# trip's code accounts for it and nothing invalidates that code afterwards.
if compiler
    struct Probe end
    const probed = Ref{Any}(nothing)
    MsgPack.msgpack_type(::Type{Probe}) = MsgPack.StringType()
    MsgPack.to_msgpack(::MsgPack.StringType, ::Probe) = (probed[] = backtrace(); "probe")
end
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
    # The round trip packs a Dict{String,Any} into an IOBuffer through this specialization; the
    # Probe is packed by the same one, so the stack shows whether its compiled body ran.
    sig = Tuple{typeof(MsgPack.pack_format), Base.GenericIOBuffer{Memory{UInt8}}, MsgPack.MapFixFormat,
                Dict{String, Any}}
    MsgPack.pack(Dict{String, Any}("p" => Probe()))
    spec(code) = code isa Core.CodeInstance ? Base.get_ci_mi(code).specTypes :
                 code isa Core.MethodInstance ? code.specTypes : nothing
    interpreted_frames = count(ip -> ip isa Base.InterpreterIP && spec(ip.code) == sig, probed[])
    compiled_frames = count(probed[]) do ip
        !(ip isa Base.InterpreterIP) &&
            any(f -> !f.inlined && spec(f.linfo) == sig, Base.StackTraces.lookup(ip))
    end
    println("FRAMES pack_format(Dict{String, Any}) compiled=", compiled_frames, " interpreted=", interpreted_frames)
    if compiled_frames == 0 || interpreted_frames != 0
        println("FAIL the round trip's pack_format did not run compiled")
        failures += 1
    end
else
    c.compiled == 0 || (println("FAIL compiled MsgPack code without a compiler"); failures += 1)
end
println(failures == 0 ? "package: pass" : "package: FAIL")
exit(failures)
