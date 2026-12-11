# This file is a part of Julia. License is MIT: https://julialang.org/license

# The stdio sequence of an image stage whose output is a file (contrib/wasm-image/stdlib.jl): a
# workload restores stdout to the IOStream after a redirection, Base.__uninit_build drops the
# stdio objects, and the output collects them. The C stdout must still reach the file after that.
using Test

if !isdefined(Base, :uninit_stdio_cglobal)
    println("SKIP: this Base leaves the C stdout at a dropped IOStream (no uninit_stdio_cglobal)")
    exit(0)
end

const CHILD = """
    empty!(Base.Multimedia.displays)
    Base.reinit_stdio()
    io = stdout isa IOContext ? stdout.io : stdout
    io isa IOStream || error("stdout is not a file")
    dropped = io.handle
    io = nothing
    redirect_stdout(() -> nothing, devnull)
    print(stdout, "buffered-")
    Base.uninit_stdio()
    GC.gc(true); GC.gc(true)
    refill = [zeros(UInt8, Base.sizeof_ios_t) for _ in 1:(1 << 14)]
    print(stderr, "\\nheld ", Core.io_pointer(Core.stdout) == dropped)
    for i in 1:3
        Core.println("line ", i)
    end
    """

@testset "C stdout after the stdio objects are dropped" begin
    mktemp() do path, out
        err = IOBuffer()
        run(pipeline(`$(Base.julia_cmd()) --startup-file=no -e $CHILD`; stdout=out, stderr=err))
        close(out)
        log = String(take!(err))
        @test endswith(log, "\nheld false")
        @test !occursin("jl_uv_writecb", log)
        @test read(path, String) == "buffered-line 1\nline 2\nline 3\n"
    end
end
