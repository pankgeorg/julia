# This file is a part of Julia. License is MIT: https://julialang.org/license

stack_count() = ccall(:jl_get_num_stack_mappings, UInt32, ())
function mark(phase, count)
    println("tasks ", phase, " ", count, " maps=", stack_count(), " gc=", Base.gc_live_bytes())
    if get(ENV, "TASK_MEMORY_PROC", "") == "1"
        for line in eachline("/proc/self/status")
            (startswith(line, "VmSize:") || startswith(line, "VmRSS:")) && println(line)
        end
    end
    flush(stdout)
end
noop() = nothing
park(gate) = wait(gate)

function churn(n)
    wait(schedule(Task(noop)))
    GC.gc()
    mark("warm", 0)
    stacks = stack_count()
    for i in 1:n
        wait(schedule(Task(noop)))
        i % 10_000 == 0 && mark("churn", i)
    end
    GC.gc()
    mark("collected", n)
    @assert stack_count() <= stacks + 1
end

function cohort(n)
    gate = Base.Event()
    work = () -> park(gate)
    stack = parse(Int, get(ENV, "TASK_STACK", "0"))
    wait(schedule(Task(noop)))
    GC.gc()
    mark("warm", 0)
    # A task given a stack size reserves its stack when it is created.
    tasks = stack == 0 ? [Task(work) for _ in 1:n] : sizehint!(Task[], n)
    GC.gc()
    mark("created", length(tasks))
    started = 0
    try
        for i in 1:n
            stack == 0 || push!(tasks, Task(work, stack))
            t = tasks[i]
            yield(t)
            started += 1
            if ispow2(started) && started >= 1024
                mark("starting", started)
            end
        end
    catch err
        err isa OutOfMemoryError || rethrow()
        mark("oom", started)
    end
    GC.gc()
    mark("suspended", started)
    notify(gate)
    for i in 1:started
        wait(tasks[i])
    end
    mark("finished", started)
    empty!(tasks)
    for _ in 1:4
        GC.gc()
    end
    mark("collected", started)
    wait(schedule(Task(noop)))
    mark("reused", started)
end

mode, count = ARGS
(mode == "cohort" ? cohort : mode == "churn" ? churn : error("unknown phase"))(parse(Int, count))
