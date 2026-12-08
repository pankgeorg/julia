# This file is a part of Julia. License is MIT: https://julialang.org/license

function collect_lines(io)
    lines = String[]
    while !eof(io)
        push!(lines, readline(io))
    end
    return lines
end

function check_stdio()
    julia = `$(Base.julia_cmd()) --startup-file=no`
    out, err = Pipe(), Pipe()
    cmd = `$julia -e 'println("out"); println(stderr, "err"); println(); print(stderr, "tail")'`
    proc = run(pipeline(cmd; stdout=out, stderr=err); wait=false)
    try
        close(out.in)
        close(err.in)
        stdout_reader = @async collect_lines(out)
        stderr_reader = @async collect_lines(err)
        while process_running(proc)
            sleep(0.01)
        end
        @assert success(proc)
        @assert fetch(stdout_reader) == ["out", ""]
        @assert fetch(stderr_reader) == ["err", "tail"]
    finally
        process_running(proc) && kill(proc)
        wait(proc)
        close(out)
        close(err)
    end

    # A child sharing this pipe with another writer cannot send EOF for it.
    out = Pipe()
    proc = run(pipeline(`$julia -e 'println("child")'`; stdout=out, stderr=out); wait=false)
    try
        @assert readline(out) == "child"
        @assert success(proc)
        writer = @async begin
            sleep(0.1)
            println(out, "parent")
            close(out.in)
        end
        @assert collect_lines(out) == ["parent"]
        wait(writer)
    finally
        process_running(proc) && kill(proc)
        wait(proc)
        close(out)
    end
    println("child stdio and exit passed")
end

check_stdio()
