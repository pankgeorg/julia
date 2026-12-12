# This file is a part of Julia. License is MIT: https://julialang.org/license

using Profile
include("guest-jit-repl/jitstats.jl")

module ProfileWork
@noinline function first_loop(duration::UInt64)
    start = time_ns()
    s = UInt(1)
    while time_ns() - start < duration
        for i in 1:256
            s = (s << 1) ⊻ (s + UInt(i))
        end
    end
    return s
end

@noinline function second_loop(duration::UInt64)
    start = time_ns()
    s = UInt(1)
    while time_ns() - start < duration
        for i in 1:256
            s = (s >> 1) ⊻ (s + UInt(i))
        end
    end
    return s
end
end

using .ProfileWork: first_loop, second_loop
for f in (first_loop, second_loop)
    f(UInt64(10_000_000))
    mode = JITStats.how(f, (UInt64,))
    println(f, " ", mode)
    @assert mode == Symbol(only(ARGS))
end

Profile.init(n=200_000, delay=0.002)
@profile begin
    Base.donotdelete(first_loop(UInt64(300_000_000)))
    Base.donotdelete(second_loop(UInt64(600_000_000)))
end
@assert !Profile.is_running()
GC.gc()
data = Profile.fetch()
frames = Profile.getdict(data)
function hits(name)
    count(ip -> haskey(frames, ip) && any(f -> f.func === name, frames[ip]), data)
end
a, b = hits(:first_loop), hits(:second_loop)
println("loop samples ", a, " ", b)
@assert a > 0 && b > 0
ticks = [data[i - Profile.META_OFFSET_CPUCYCLECLOCK] for i in eachindex(data) if Profile.is_block_end(data, i)]
gaps = sort!(diff(ticks))
println("sample gaps (ns) median ", gaps[cld(end, 2)], " max ", last(gaps))
io = IOBuffer()
Profile.print(IOContext(io, :displaysize => (100, 160)), data, frames; format=:flat)
report = String(take!(io))
print(report)
@assert occursin("first_loop", report) && occursin("second_loop", report)

@noinline parked(ch) = take!(ch)
ch = Channel{Nothing}(1)
t = @async parked(ch)
yield()
Profile.clear()
@profile_walltime sleep(0.1)
put!(ch, nothing)
wait(t)
wall, locations = Profile.retrieve()
ends = findall(i -> Profile.is_block_end(wall, i), eachindex(wall))
@assert all(i -> wall[i - Profile.META_OFFSET_SLEEPSTATE] == 3, ends)
@assert any(i -> wall[i - Profile.META_OFFSET_TASKID] == UInt(pointer_from_objref(t)), ends)
@assert any(trace -> any(f -> f.func === :parked, trace), values(locations))
Profile.print(IOContext(io, :displaysize => (100, 160)), wall, locations)
@assert occursin("parked", String(take!(io)))
println("wall samples ", length(ends))

Profile.init(n=32, delay=0.0001)
@profile first_loop(UInt64(20_000_000))
@assert Profile.is_buffer_full() && 0 < Profile.len_data() <= 32
@assert Profile.is_block_end(Profile.fetch(limitwarn=false), Profile.len_data())
println("profile ok")
