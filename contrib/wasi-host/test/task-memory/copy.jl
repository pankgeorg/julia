# This file is a part of Julia. License is MIT: https://julialang.org/license
# Tasks that suspend deep in their frames, interleaved, with collections while they are suspended:
# each must find its own frames, and the objects only they hold, intact when it resumes.
#   copy.jl [TASKS] [DEPTH]

function nest(n, tag)
    n == 0 && return Any[]
    held = [tag, n]                      # reachable only from this frame
    yield()
    n % 7 == 0 && GC.gc(n % 21 == 0)
    r = nest(n - 1, tag)
    push!(r, held)
    return r
end

function check(tasks, depth)
    ts = [Task(() -> nest(depth - 3k, k)) for k in 1:tasks]
    foreach(schedule, ts)
    for (k, t) in enumerate(ts)
        r = fetch(t)
        n = depth - 3k
        @assert length(r) == n
        for (i, held) in enumerate(r)
            @assert held == [k, i] (k, i, held)
        end
    end
    println("copy: ", tasks, " tasks, depths ", depth - 3tasks, " to ", depth - 3, " ok")
end

check(isempty(ARGS) ? 8 : parse(Int, ARGS[1]), length(ARGS) < 2 ? 120 : parse(Int, ARGS[2]))
