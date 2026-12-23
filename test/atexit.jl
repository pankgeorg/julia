# This file is a part of Julia. License is MIT: https://julialang.org/license

using Test

@testset "atexit.jl" begin
    function _atexit_tests_gen_cmd_eval(expr::String, flags::Cmd=``; threads=2)
        # We run the atexit tests with 2 threads, for the parallelism tests at the end.
        cmd_eval = ```
        $(Base.julia_cmd()) $flags -t$threads -e $(expr)
        ```
        return cmd_eval
    end
    function _atexit_tests_gen_cmd_script(temp_dir::String, expr::String)
        script, io = mktemp(temp_dir)
        println(io, expr)
        close(io)
        # We run the atexit tests with 2 threads, for the parallelism tests at the end.
        cmd_script = ```
        $(Base.julia_cmd()) -t2 $(script)
        ```
        return cmd_script
    end
    atexit_temp_dir = mktempdir()
    atexit(() -> rm(atexit_temp_dir; force = true, recursive = true))
    @testset "these should exit with exit code 0" begin
        julia_expr_list = Dict(
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            """
            atexit(() -> exit(0))
            exit(22)
            """ => 0,
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            """
            atexit(exitcode -> exitcode > 10 && exit(0))
            exit(22)
            """ => 0,
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            )
        for julia_expr in keys(julia_expr_list)
            cmd_eval = _atexit_tests_gen_cmd_eval(julia_expr)
            cmd_script = _atexit_tests_gen_cmd_script(atexit_temp_dir, julia_expr)
            expected_exit_code = julia_expr_list[julia_expr]
            @test success(cmd_eval)
            @test success(cmd_script)
            p_eval = run(cmd_eval; wait = false)
            p_script = run(cmd_script; wait = false)
            wait(p_eval)
            wait(p_script)
            @test p_eval.exitcode == expected_exit_code
            @test p_script.exitcode == expected_exit_code
        end
    end
    @testset "these should exit with exit code 1" begin
        julia_expr_list = Dict(
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            """
            atexit(() -> exit(1))
            exit(22)
            """ => 1,
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            """
            atexit(() -> ("No error"))
            atexit(() -> exit(1))
            exit(22)
            """ => 1,
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            """
            atexit(() -> exit(1))
            atexit(() -> exit(1))
            exit(22)
            """ => 1,
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            )
        for julia_expr in keys(julia_expr_list)
            cmd_eval = _atexit_tests_gen_cmd_eval(julia_expr)
            cmd_script = _atexit_tests_gen_cmd_script(atexit_temp_dir, julia_expr)
            expected_exit_code = julia_expr_list[julia_expr]
            @test_throws ProcessFailedException run(cmd_eval)
            @test_throws ProcessFailedException run(cmd_script)
            p_eval = run(cmd_eval; wait = false)
            p_script = run(cmd_script; wait = false)
            wait(p_eval)
            wait(p_script)
            @test p_eval.exitcode == expected_exit_code
            @test p_script.exitcode == expected_exit_code
        end
    end
    @testset "test exit codes other than 0 or 1" begin
        julia_expr_list = Dict(
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            """
            atexit(() -> exit(13))
            exit(22)
            """ => 13,
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            """
            atexit(exitcode -> exit(exitcode+3))
            exit(22)
            """ => 25,
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            """
            atexit(() -> ("No error"))
            atexit(() -> exit(5))
            exit(22)
            """ => 5,
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            """
            atexit(() -> exit(33))
            atexit(() -> exit(33))
            exit(22)
            """ => 33,
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            """
            atexit(() -> exit(21))
            atexit(() -> exit(21))
            exit(22)
            """ => 21,
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            )
        for julia_expr in keys(julia_expr_list)
            cmd_eval = _atexit_tests_gen_cmd_eval(julia_expr)
            cmd_script = _atexit_tests_gen_cmd_script(atexit_temp_dir, julia_expr)
            expected_exit_code = julia_expr_list[julia_expr]
            @test_throws(ProcessFailedException, run(cmd_eval))
            @test_throws(ProcessFailedException, run(cmd_script))
            p_eval = run(cmd_eval; wait = false)
            p_script = run(cmd_script; wait = false)
            wait(p_eval)
            wait(p_script)
            @test p_eval.exitcode == expected_exit_code
            @test p_script.exitcode == expected_exit_code
        end
    end
    @testset "test what happens if multiple places call exit(n)" begin
        julia_expr_list = Dict(
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            """
            atexit(() -> exit(22))
            atexit(() -> exit(11))
            atexit(() -> exit(33))
            """ => 22,
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            """
            atexit(() -> exit(4))
            atexit(() -> exit(16))
            atexit(() -> exit(7))
            exit(22)
            """ => 4,
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            """
            atexit(() -> exit(21))
            atexit(exitcode -> exit(exitcode+3))
            exit(22)
            """ => 21,
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            """
            atexit(exitcode -> exit(exitcode+3))
            atexit(() -> exit(21))
            exit(22)
            """ => 24,
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            )
        for julia_expr in keys(julia_expr_list)
            cmd_eval = _atexit_tests_gen_cmd_eval(julia_expr)
            cmd_script = _atexit_tests_gen_cmd_script(atexit_temp_dir, julia_expr)
            expected_exit_code = julia_expr_list[julia_expr]
            @test_throws(ProcessFailedException, run(cmd_eval))
            @test_throws(ProcessFailedException, run(cmd_script))
            p_eval = run(cmd_eval; wait = false)
            p_script = run(cmd_script; wait = false)
            wait(p_eval)
            wait(p_script)
            @test p_eval.exitcode == expected_exit_code
            @test p_script.exitcode == expected_exit_code
        end
    end
    @testset "buffered stdout at exit" begin
        # The draining reader observes pending output, while a full pipe must not hold exit open.
        buffered = """
            Base.buffer_writes(stdout isa IOContext ? stdout.io : stdout, 4096)
            print("buffered")
            atexit(() -> print("+hook"))
            """
        cmd = _atexit_tests_gen_cmd_eval(buffered * "exit(23)")
        output = read(ignorestatus(cmd), String)
        if Sys.iswindows()
            # A bounded flush of Windows console and pipe handles is unverified.
            @test_broken output == "buffered+hook"
        else
            @test output == "buffered+hook"
        end
        if Sys.isunix()
            err = Pipe()
            run(pipeline(ignorestatus(_atexit_tests_gen_cmd_eval("""
                Base.buffer_writes(stderr isa IOContext ? stderr.io : stderr, 4096)
                write(stderr, "buffered")
                atexit(() -> println(stderr, "+hook"))
                exit(23)
                """)); stderr=err))
            close(err.in)
            @test read(err, String) == "buffered+hook\n"
            close(err)
            wrapped = _atexit_tests_gen_cmd_eval("""
                struct PipeWriter <: Base.AbstractPipe
                    sink::IO
                end
                Base.pipe_writer(io::PipeWriter) = io.sink
                redirect_stdout(PipeWriter(stdout isa IOContext ? stdout.io : stdout))
                Base.buffer_writes(stdout, 4096)
                print("wrapped")
                exit(23)
                """)
            @test read(ignorestatus(wrapped), String) == "wrapped"
            @test success(_atexit_tests_gen_cmd_eval("""
                pipe = Base.link_pipe!(Pipe(); writer_supports_async=true)
                Base.buffer_writes(pipe.in, 4096)
                write(pipe.in, "pending")
                status = pipe.in.status
                pipe.in.status = Base.StatusClosing
                Base._flush_atexit_buffer(pipe)
                @assert bytesavailable(pipe.in.sendbuf) == 7
                pipe.in.status = status
                flush(pipe.in)
                @assert read(pipe.out, 7) == b"pending"

                Base.buffer_writes(pipe.out, 4096)
                write(pipe.out.sendbuf, "pending")
                Base._flush_atexit_buffer(pipe.out)
                @assert bytesavailable(pipe.out.sendbuf) == 7
                close(pipe)
                """))
            for close_stdout in ("close(out)", "finalize(out)")
                err, out = Pipe(), Pipe()
                run(pipeline(ignorestatus(_atexit_tests_gen_cmd_eval("""
                    out = stdout isa IOContext ? stdout.io : stdout
                    Base.buffer_writes(out, 4096)
                    print("buffered")
                    $close_stdout
                    Base.buffer_writes(stderr isa IOContext ? stderr.io : stderr, 4096)
                    print(stderr, "stderr")
                    exit(23)
                    """)); stderr=err, stdout=out))
                close(out.in)
                close(out)
                close(err.in)
                @test read(err, String) == "stderr"
                close(err)
            end
        end
        if !Sys.iswindows()
            pipe = Base.link_pipe!(Pipe(); writer_supports_async=true)
            ready = joinpath(atexit_temp_dir, "buffered-exit-ready")
            child = _atexit_tests_gen_cmd_eval(buffered * "touch($(repr(ready))); exit(23)")
            try
                fd = Base._fd(pipe.in)
                bytes = zeros(UInt8, 4096)
                for n in (length(bytes), 1)
                    while ccall(:write, Cssize_t, (Cint, Ptr{UInt8}, Csize_t), fd, bytes, n) > 0
                    end
                    @test Base.Libc.errno() == Base.Libc.EAGAIN
                end
                proc = run(pipeline(ignorestatus(child); stdout=pipe.in); wait=false)
                try
                    @test timedwait(() -> isfile(ready) || process_exited(proc), 30) == :ok
                    @test isfile(ready)
                    @test timedwait(() -> process_exited(proc), 2) == :ok
                    @test process_exited(proc) && proc.exitcode == 23
                finally
                    if process_running(proc)
                        kill(proc, Base.SIGKILL)
                    end
                    wait(proc)
                end
            finally
                close(pipe.in)
                close(pipe.out)
            end
        end
        if Sys.isunix()
            commands = (cmd,)
            if Sys.KERNEL !== :WASI
                default_sigpipe = _atexit_tests_gen_cmd_eval("""
                    ccall(:signal, Ptr{Cvoid}, (Cint, Ptr{Cvoid}), Base.SIGPIPE, C_NULL)
                    """ * buffered * "exit(23)", `--handle-signals=no`; threads=1)
                commands = (cmd, default_sigpipe)
            end
            for child in commands
                pipe = Base.link_pipe!(Pipe(); writer_supports_async=true)
                close(pipe.out)
                try
                    proc = run(pipeline(ignorestatus(child); stdout=pipe.in); wait=false)
                    try
                        @test timedwait(() -> process_exited(proc), 30) == :ok
                        @test process_exited(proc) && proc.exitcode == 23
                    finally
                        if process_running(proc)
                            kill(proc, Base.SIGKILL)
                        end
                        wait(proc)
                    end
                finally
                    close(pipe.in)
                end
            end
        end
    end
    @testset "test calling atexit() in parallel with running atexit hooks." begin
        # These tests cover 3 parallelism cases, as described by the following comments.
        julia_expr_list = Dict(
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            # 1. registering a hook from inside a hook
            """
            atexit() do
                atexit() do
                    exit(11)
                end
            end
            # This will attempt to exit 0, but the execution of the atexit hook will
            # register another hook, which will exit 11.
            exit(0)
            """ => 11,
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            # 2. registering a hook from another thread while hooks are running
            """
            c = Channel()
            # This hook must execute _last_. (Execution is LIFO.)
            atexit() do
                put!(c, nothing)
                put!(c, nothing)
            end
            atexit() do
                # This will run in a concurrent task, testing that we can register atexit
                # hooks from another task while running atexit hooks.
                Threads.@spawn begin
                    take!(c) # block on c
                    atexit() do
                        exit(11)
                    end
                    take!(c) # keep the _atexit() loop alive until we've added another item.
                end
            end
            exit(0)
            """ => 11,
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            # 3. attempting to register a hook after all hooks have finished (disallowed)
            """
            const atexit_has_finished = Threads.Atomic{Int}(0)
            atexit() do
                Threads.@spawn begin
                    # Block until the atexit hooks have all finished. We use a manual "spin
                    # lock" because task switch is disallowed inside the finalizer, below.
                    @atomic atexit_has_finished[] = 1
                    while atexit_has_finished[] == 1; GC.safepoint(); end
                    try
                        # By the time this runs, all the atexit hooks will be done.
                        # So this will throw.
                        atexit() do
                            exit(11)
                        end
                    catch
                        # Meaning we _actually_ exit 22.
                        exit(22)
                    end
                end
                while atexit_has_finished[] == 0; GC.safepoint(); end
            end
            # Finalizers run after the atexit hooks, so this blocks exit until the spawned
            # task above gets a chance to run.
            x = []
            finalizer(x) do x
                # Allow the spawned task to finish
                @atomic atexit_has_finished[] = 2
                # Then spin forever to prevent exit.
                while atexit_has_finished[] == 2; GC.safepoint(); end
            end
            exit(0)
            """ => 22,
            # ++++++++++++++++++++++++++++++++++++++++++++++++++++++++
            )
        for julia_expr in keys(julia_expr_list)
            cmd_eval = _atexit_tests_gen_cmd_eval(julia_expr)
            cmd_script = _atexit_tests_gen_cmd_script(atexit_temp_dir, julia_expr)
            expected_exit_code = julia_expr_list[julia_expr]
            @test_throws(ProcessFailedException, run(cmd_eval))
            @test_throws(ProcessFailedException, run(cmd_script))
            p_eval = run(cmd_eval; wait = false)
            p_script = run(cmd_script; wait = false)
            wait(p_eval)
            wait(p_script)
            @test p_eval.exitcode == expected_exit_code
            @test p_script.exitcode == expected_exit_code
        end
    end
    rm(atexit_temp_dir; force = true, recursive = true)
end
