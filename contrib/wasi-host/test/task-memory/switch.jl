# This file is a part of Julia. License is MIT: https://julialang.org/license
# The cost of a yield round trip between two tasks that suspend DEPTH interpreted frames deep:
#   switch.jl N SIZE DEPTH...   SIZE 0 is a task without a stack size
# One line per depth: the time per round trip (two switches) and, for comparison, per yield of
# a task that is the only one runnable (no switch).

at_depth(f, d) = d == 0 ? f() : at_depth(f, d - 1) + 0
spin(n) = (for _ in 1:n; yield(); end; 0)
make(f, size) = size == 0 ? Task(f) : Task(f, size)

function active_bytes(t)
    p = [Ptr{UInt8}(0) for _ in 1:4]
    GC.@preserve p ccall(:jl_active_task_stack, Cvoid, (Any, Ptr{Ptr{UInt8}}, Ptr{Ptr{UInt8}}, Ptr{Ptr{UInt8}}, Ptr{Ptr{UInt8}}),
                         t, pointer(p, 1), pointer(p, 2), pointer(p, 3), pointer(p, 4))
    return Int(p[2] - p[1]), Int(p[4] - p[3])
end

function measure(n, size, depth)
    solo = make(() -> at_depth(() -> spin(n), depth), size)
    t0 = time_ns(); wait(schedule(solo)); t_solo = time_ns() - t0
    a = make(() -> at_depth(() -> spin(n), depth), size)
    b = make(() -> at_depth(() -> spin(n), depth), size)
    t0 = time_ns()
    schedule(a); schedule(b)
    yield()                                  # both started and suspended in their first yield
    used, total = active_bytes(a)
    wait(a); wait(b)
    t_pair = time_ns() - t0
    println("switch size=", size, " depth=", depth, " n=", n,
            " round_trip_us=", round(t_pair / n / 1000, digits = 2),
            " solo_yield_us=", round(t_solo / n / 1000, digits = 2),
            " suspended_bytes=", used, " of ", total)
    flush(stdout)
end

n = parse(Int, ARGS[1]); size = parse(Int, ARGS[2])
measure(min(n, 100), size, 0)                # warm up
for d in ARGS[3:end]
    measure(n, size, parse(Int, d))
end
