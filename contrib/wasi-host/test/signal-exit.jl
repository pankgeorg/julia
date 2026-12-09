# This file is a part of Julia. License is MIT: https://julialang.org/license

const finalizer_target = Ref(0)
const foreign_lib = get(ENV, "SIGNAL_EXIT_PROBE_LIB", "")
const base_overlay = get(ENV, "SIGNAL_EXIT_BASE_OVERLAY", "")
isempty(base_overlay) || Base.include(Base, base_overlay)

@noinline function loop_without_yield()
    deadline = time_ns() + 450_000_000
    while time_ns() < deadline
    end
end

function send_self(sender, sig)
    if sender == "raise"
        @assert ccall(:raise, Cint, (Cint,), sig) == 0
    elseif sender == "kill"
        @assert ccall(:uv_kill, Cint, (Cint, Cint), getpid(), sig) == 0
    end
end

function exercise(sender, state, sig, count)
    for _ in 1:count
        send_self(sender, sig)
    end
    if state == "wait" || state == "observed"
        sleep(0.45)
    elseif state == "locked"
        sleep(0.25)
    elseif state == "poll"
        loop_without_yield()
    elseif state == "read"
        byte = Ref{UInt8}(0)
        result = ccall(:read, Cssize_t, (Cint, Ref{UInt8}, Csize_t), 0, byte, 1)
        println(stderr, "read=", result, " errno=", result < 0 ? Base.Libc.errno() : 0)
    elseif state == "foreign"
        if isempty(foreign_lib)
            ccall(:uv_sleep, Cvoid, (Cuint,), 450)
        else
            ccall((:signal_exit_foreign_work, foreign_lib), Cvoid, ())
        end
        println(stderr, "returned from C")
        sleep(0.03)
    else
        error("unknown state $state")
    end
end

function managed(args)
    _, state, sig, setting, count = args
    rd, wr, input = Pipe(), Pipe(), Pipe()
    cmd = `$(Base.julia_cmd()) --startup-file=no --history-file=no $(@__FILE__) child $state $sig $setting $count`
    proc = run(pipeline(cmd; stdin=input, stdout=wr, stderr=rd); wait=false)
    close(input.out)
    close(wr.in)
    close(rd.in)
    err = @async begin
        for line in eachline(rd)
            println(stderr, line)
            if startswith(line, "ready|")
                @async begin
                    sleep(0.06)
                    for _ in 1:parse(Int, count)
                        process_running(proc) || break
                        kill(proc, parse(Int, sig))
                        sleep(0.04)
                    end
                end
                @async begin
                    sleep(0.3)
                    close(input.in)
                end
            end
        end
    end
    print(read(wr, String))
    wait(proc)
    wait(err)
    println(stderr, "child exitcode=", proc.exitcode, " termsignal=", proc.termsignal)
end

function main(args)
    sender, state, sig, setting, count = args
    if sender == "managed"
        managed(args)
        return
    end
    Base.exit_on_sigint(setting == "1")
    if !isempty(foreign_lib)
        ccall(:jl_set_profile_peek_duration, Cvoid, (Cdouble,), 0.12)
    end
    guard = ReentrantLock()
    atexit() do code
        println(stderr, "atexit=", code)
        state == "locked" && println(stderr, "lock held at exit=", islocked(guard))
    end
    finalizer(_ -> println(stderr, "finalizer"), finalizer_target)
    path, io = mktemp(pwd())
    close(io)
    Base.buffer_writes(stdout, 4096)
    print("buffered stdout")
    if state == "read"
        @assert ccall(:fcntl, Cint, (Cint, Cint, Cint...), 0, 4, 0) == 0
    end
    precompile(exercise, (String, String, Int, Int))
    state == "observed" && Base.SignalCondition(parse(Int, sig))
    state == "locked" && lock(guard)
    println(stderr, "ready|", path)
    try
        try
            exercise(sender, state, parse(Int, sig), parse(Int, count))
        finally
            state == "locked" && unlock(guard)
        end
    catch e
        e isa InterruptException || rethrow()
        println(stderr, "InterruptException")
        if count != "1" && sender in ("child", "external")
            deadline = time_ns() + 300_000_000
            while time_ns() < deadline
                try
                    sleep(0.03)
                catch again
                    again isa InterruptException || rethrow()
                    println(stderr, "InterruptException")
                end
            end
        end
    end
end

main(ARGS)
