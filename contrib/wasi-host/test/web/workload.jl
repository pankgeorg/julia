# Checks of the scheduler, timers and files, one line each:
#   CHECK name PASS|FAIL detail
check(name, ok, detail = "") = println("CHECK ", name, " ", ok ? "PASS" : "FAIL", " ", detail)
elapsed(t) = round(time() - t; digits = 3)

# Tasks started in reverse order wake in the order of their deadlines. The
# first round compiles the path (lazily, in some engines slower than the
# spacing); the second is checked.
function sleepers(step)
    order = Int[]
    @sync for i in 5:-1:1
        @async (sleep(step * i); push!(order, i))
    end
    return order
end
sleepers(0.001)
let t = time(), order = sleepers(0.1)
    check("sync-async-sleep", order == 1:5, "order $order in $(elapsed(t)) s")
end
let t = time(), tasks = [Task(() -> sum(1:10)) for _ in 1:2000]
    foreach(schedule, tasks)
    check("task-churn", sum(fetch, tasks) == 2000 * 55, "2000 tasks in $(elapsed(t)) s")
end
let c = Channel{Int}(0), t = time()
    producer = @async (for i in 1:1000; put!(c, i); end; close(c))
    check("channel", sum(c) == 500500, "1000 handoffs in $(elapsed(t)) s")
end
let t = time()
    sleep(0.5)
    d = time() - t
    check("sleep", 0.45 <= d < 1.5, "slept $(round(d; digits = 3)) s")
end
let fired = Ref(0), t = time()
    tm = Timer(_ -> fired[] += 1, 0.1; interval = 0.1)
    sleep(0.55)
    close(tm)
    check("timer", 3 <= fired[] <= 6, "$(fired[]) ticks of 0.1 s in $(elapsed(t)) s")
end
let d = Sys.STDLIB, t = time()
    entries = readdir(d)
    check("stdlib-readdir", length(entries) > 50, "$(length(entries)) entries in $d")
    s = read(joinpath(d, "UUIDs", "src", "UUIDs.jl"), String)
    check("stdlib-read", occursin("module UUIDs", s), "UUIDs.jl $(sizeof(s)) bytes")
    n = 0; bytes = 0
    for (root, dirs, files) in walkdir(d), f in files
        n += 1
        bytes += filesize(joinpath(root, f))
    end
    check("stdlib-walk", n > 1000, "$n files, $bytes bytes in $(elapsed(t)) s")
end
let p = joinpath(mktempdir(), "x.txt")
    write(p, "hello")
    open(p, "a") do io; write(io, " world"); end
    check("tmp-write-read", read(p, String) == "hello world" && filesize(p) == 11, p)
    mv(p, p * ".2"); rm(dirname(p); recursive = true)
    check("tmp-rm", !isdir(dirname(p)))
end
let t = time()
    @eval using UUIDs
    u = UUIDs.uuid5(UUIDs.UUID("6ba7b810-9dad-11d1-80b4-00c04fd430c8"), "julia")
    check("using-UUIDs-from-source", string(u) == "00ca23ad-40ef-500c-a910-157de3950d07", "$u in $(elapsed(t)) s")
end
check("homedir-pwd", homedir() == ENV["HOME"] && pwd() == ENV["PWD"], "$(homedir()) $(pwd())")
# Cost of a task switch (interpreted loops, the second round measured).
function switches(n)
    other = @async for i in 1:n; yield(); end
    t = time_ns()
    for i in 1:n; yield(); end
    wait(other)
    return (time_ns() - t) / 2n
end
switches(100)
println("INFO yield: ", round(Int, switches(10_000)), " ns per task switch")
println("CHECKS DONE")
