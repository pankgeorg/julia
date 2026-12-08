# This file is a part of Julia. License is MIT: https://julialang.org/license

using Test, Sockets

julia = `$(Base.julia_cmd()) --startup-file=no --color=no`

@testset "Inherited child descriptors" begin
    buf = IOBuffer()
    run(pipeline(`$julia -e 'println(Base.PipeEndpoint(RawFD(3)), "Hello")'`, 3 => buf))
    @test String(take!(buf)) == "Hello\n"

    text = "input-test-text"
    code = """
        input = Base.open(RawFD(14))
        output = Base.open(RawFD(15))
        write(output, input)
        """
    cmd = Base.CmdRedirect(Base.CmdRedirect(`$julia -E $code`, IOBuffer(text), 14, true), buf, 15, false)
    @test read(cmd, String) == string(ncodeunits(text), '\n')
    @test String(take!(buf)) == text

    mktempdir() do dir
        path = joinpath(dir, "test.sock")
        server = Sockets.PipeServer()
        try
            bind(server, path)
            err = try
                run(`$julia -e 'exit(2)'`, devnull, devnull, stderr, server)
            catch e
                e
            end
            @test err isa Base.IOError && err.code == Base.UV_ENOTSUP
            listen(server)
            client = Sockets.connect(path)
            accepted = accept(server)
            try
                echo = `$julia -e 'io = Base.PipeEndpoint(RawFD(3)); write(io, read(io, UInt8)); close(io)'`
                child = run(echo, devnull, devnull, stderr, accepted; wait=false)
                close(accepted)
                write(client, 0x7f)
                @test read(client, UInt8) == 0x7f
                @test success(child)
            finally
                close(client)
                close(accepted)
            end
        finally
            close(server)
        end
    end
end

@testset "A connection the parent has read from" begin
    mktempdir() do dir
        path = joinpath(dir, "rest.sock")
        server = listen(path)
        client = Sockets.connect(path)
        accepted = accept(server)
        try
            write(client, "A")
            @test read(accepted, 1) == b"A"
            write(client, "BC")
            sleep(0.3)
            rest = `$julia -e 'print(read(Base.PipeEndpoint(RawFD(3)), String))'`
            proc = open(Base.CmdRedirect(rest, accepted, 3, true))
            write(client, "D")
            close(client)
            @test read(proc, String) == "BCD"
            @test success(proc)
        finally
            close(client)
            close(accepted)
            close(server)
        end
    end
end

@testset "Inherited regular files" begin
    mktempdir() do dir
        path = joinpath(dir, "log")
        open(path, "w") do io
            write(io, "header\n")
            flush(io)
            code = """
                f = Base.Filesystem.File(RawFD(3))
                print(position(f))
                write(f, "child\\n")
                close(f)
                """
            @test read(Base.CmdRedirect(`$julia -e $code`, io, 3, false), String) == "7"
            # The child's position starts at the parent's; each moves its own.
            @test position(io) == 7
        end
        @test read(path, String) == "header\nchild\n"
        open(path, "a") do io
            code = "f = Base.Filesystem.File(RawFD(3)); write(f, \"appended\\n\"); close(f)"
            run(Base.CmdRedirect(`$julia -e $code`, io, 3, false))
            seekend(io)
            write(io, "parent\n")
        end
        @test read(path, String) == "header\nchild\nappended\nparent\n"
    end
end

@testset "A descriptor a child does not pass on" begin
    leafcode = """
        io = Base.PipeEndpoint(RawFD(3))
        println(io, isdir("/proc/self/fd") ? readlink("/proc/self/fd/5") : "/dev/null")
        close(io)
        read(stdin, UInt8)
        """
    leaf = `$julia -e $leafcode`
    middlecode = """
        three = Base.PipeEndpoint(RawFD(3))
        five = Base.PipeEndpoint(RawFD(5))
        leaf = run(Base.CmdRedirect(Cmd($(repr(leaf.exec))), three, 3, false), stdin, stdout, stderr; wait=false)
        write(five, "M")
        close(five)
        wait(leaf)
        exit(leaf.exitcode == 0 ? 28 : 1)
        """
    three, five, input = Pipe(), Pipe(), Pipe()
    for p in (three, five, input)
        Base.link_pipe!(p; reader_supports_async=true, writer_supports_async=true)
    end
    cmd = Base.CmdRedirect(Base.CmdRedirect(`$julia -e $middlecode`, three, 3, false), five, 5, false)
    proc = run(cmd, input, stdout, stderr; wait=false)
    close(three.in)
    close(five.in)
    close(input.out)
    try
        @test readline(three) == "/dev/null"
        rest = @async read(five, String)
        @test timedwait(() -> istaskdone(rest), 30) === :ok
        @test fetch(rest) == "M"
        @test process_running(proc)
        write(input, 0x01)
        close(input.in)
        wait(proc)
        @test proc.exitcode == 28
    finally
        process_running(proc) && kill(proc, Base.SIGKILL)
        wait(proc)
        close(three)
        close(five)
        close(input)
    end
end

@testset "Other commands under the default host policy" begin
    @test read(`sh -c 'echo native'`, String) == "native\n"
    err = try
        run(`/nonexistent/spawn-fds-command`)
    catch e
        e
    end
    @test err isa Base.IOError && err.code == Base.UV_ENOENT
end

@testset "Child environment and native start-up" begin
    code = """
        native = isfile("/proc/self/environ") ? read("/proc/self/environ", String) : ""
        print(ENV["SPAWN_FDS_GUEST"], '|', ENV["NODE_OPTIONS"], '|',
              occursin("SPAWN_FDS_GUEST", native), '|', occursin("--no-such-node-option", native))
        """
    withenv("SPAWN_FDS_GUEST" => "guest only", "NODE_OPTIONS" => "--no-such-node-option") do
        @test read(`$julia -e $code`, String) == "guest only|--no-such-node-option|false|false"
    end
end

@testset "Julia child processes" begin
    cat = `$julia -e 'write(stdout, read(stdin))'`
    emit = `$julia -e 'println("first"); println(stderr, "second")'`
    quiet = pipeline(emit; stderr=devnull)
    @test read(pipeline(quiet, cat), String) == "first\n"
    @test read(pipeline(quiet, cat & cat), String) == "first\n"
    mktempdir() do dir
        path = joinpath(dir, "out")
        run(pipeline(quiet; stdout=path))
        run(pipeline(quiet; stdout=path, append=true))
        @test read(pipeline(path, cat), String) == "first\nfirst\n"
        @test success(pipeline(emit; stdout=devnull, stderr=devnull))
        cmd = addenv(Cmd(`$julia -e 'println(get(ENV, "SPAWN_FDS", "")); println(pwd())'`; dir),
                     "SPAWN_FDS" => "value with spaces")
        @test read(cmd, String) == "value with spaces\n$dir\n"
        svc = `$julia -e 'println(get(ENV, "SPAWN_FDS", ""))'`
        withenv("SPAWN_FDS" => "inherited") do
            @test read(svc, String) == "inherited\n"
            @test read(addenv(svc, "SPAWN_FDS" => "override"), String) == "override\n"
        end
    end

    binary = repeat(UInt8[0x00, 0x0a, 0x80, 0xff], 1 << 19)
    open(cat, "r+") do proc
        @sync begin
            @async begin
                write(proc, binary)
                closewrite(proc)
            end
            @test read(proc) == binary
        end
    end

    out = IOBuffer()
    open(cat, "w", out) do proc
        write(proc, "write only")
    end
    @test String(take!(out)) == "write only"
    @test open(read, `$julia -e 'write(stdout, UInt8[0, 0xff])'`) == UInt8[0, 0xff]

    p = run(ignorestatus(`$julia -e 'exit(23)'`))
    @test process_exited(p) && !process_running(p)
    @test p.exitcode == 23
    @test_throws ProcessFailedException run(`$julia -e 'exit(23)'`)
    for (signal, detached) in ((Base.SIGTERM, false), (Base.SIGKILL, true))
        cmd = Cmd(`$julia -e 'println("ready"); sleep(30)'`; detach=detached)
        proc = open(cmd)
        try
            @test readline(proc) == "ready"
            @test process_running(proc) && !process_exited(proc)
            @test_throws Base.IOError kill(proc, typemax(Cint))
            kill(getpid(proc), 0)
            kill(proc, signal)
            wait(proc)
            @test process_exited(proc) && proc.termsignal == signal
            kill(proc)
        finally
            process_running(proc) && kill(proc, Base.SIGKILL)
            wait(proc)
            close(proc.out)
        end
    end

    watcher = open(`$julia -e 'Base.exit_on_sigint(false);
                              try; println("ready"); sleep(30);
                              catch e; e isa InterruptException || rethrow(); println("interrupted"); end'`)
    try
        @test readline(watcher) == "ready"
        # SIGINT is caught only while the child waits; before that it takes
        # the default action and ends the child.
        sleep(0.25)
        kill(watcher, Base.SIGINT)
        @test readline(watcher) == "interrupted"
        @test success(watcher)
    finally
        process_running(watcher) && kill(watcher, Base.SIGKILL)
        wait(watcher)
        close(watcher.out)
    end

    mktempdir() do dir
        marker = joinpath(dir, "detached")
        worker_code = "sleep(1); write($(repr(marker)), \"done\")"
        supervisor_code = """
            worker = Cmd(vcat(Base.julia_cmd().exec, ["-e", $(repr(worker_code))]))
            println(getpid(run(detach(worker); wait=false)))
            """
        pid = parse(Cint, readchomp(`$julia -e $supervisor_code`))
        completed = timedwait(() -> isfile(marker) && read(marker, String) == "done", 20)
        @test completed === :ok
        if completed !== :ok
            try
                kill(pid, Base.SIGKILL)
            catch e
                e isa Base.IOError && e.code == Base.UV_ESRCH || rethrow()
            end
        end
    end

    cmd = `$julia -e 'write(stdout, "done"); closewrite(stdout); close(stdout); read(stdin, UInt8)'`
    proc = open(cmd, "r+")
    try
        @test read(proc.out, String) == "done"
        @test process_running(proc)
        write(proc, 0x01)
        closewrite(proc)
        @test success(proc)
    finally
        process_running(proc) && kill(proc, Base.SIGKILL)
        wait(proc)
    end
end
