# This file is a part of Julia. License is MIT: https://julialang.org/license

include("precompile-roots.jl")
include("precompile-workloads/array-priorities.jl")

const WORKLOADS = ("arrays", "libraries", "pkg")
const LOOPBACK_PROXY = "http://127.0.0.1:9"
const PROXY_NAMES = ("http_proxy", "https_proxy", "all_proxy", "ftp_proxy", "rsync_proxy")

function trace_workload(workdir, name)
    depot = mkpath(joinpath(workdir, name))
    trace = joinpath(workdir, name * ".trace")
    workload = joinpath(@__DIR__, "precompile-workloads", name * ".jl")
    settings = [
        "JULIA_DEPOT_PATH" => depot, "JULIA_LOAD_PATH" => "@stdlib", "JULIA_PROJECT" => nothing,
        "OPENBLAS_NUM_THREADS" => "1", "JULIA_PKG_OFFLINE" => "true",
        "JULIA_PKG_PRECOMPILE_AUTO" => "0", "JULIA_PKG_TELEMETRY" => "false",
        "JULIA_PKG_SERVER" => LOOPBACK_PROXY,
        "no_proxy" => "127.0.0.1,localhost", "NO_PROXY" => "127.0.0.1,localhost",
    ]
    for proxy in PROXY_NAMES
        push!(settings, proxy => LOOPBACK_PROXY, uppercase(proxy) => LOOPBACK_PROXY)
    end
    julia = Base.julia_cmd()[1]
    command = `$julia --threads=1 --startup-file=no --history-file=no
        --compiled-modules=existing --trace-compile=$trace $workload`
    # A spawn failure can contain the child command's environment.
    process = try
        run(addenv(command, settings...); wait = false)
    catch e
        e isa InterruptException && rethrow()
        nothing
    end
    process === nothing && error("could not start trace workload $name")
    wait(process)
    status = iszero(process.termsignal) ? process.exitcode : 128 + process.termsignal
    iszero(status) || error("trace workload $name exited with status $status")
    return readlines(trace)
end

function load_resident_libraries()
    names = readlines(joinpath(@__DIR__, "stdlib-full.txt"))
    previous_path = copy(LOAD_PATH)
    previous_project = Base.ACTIVE_PROJECT[]
    try
        empty!(LOAD_PATH)
        push!(LOAD_PATH, "@stdlib")
        Base.set_active_project(nothing)
        return Dict(Symbol(name) => Base.require(Main, Symbol(name)) for name in names)
    finally
        empty!(LOAD_PATH)
        append!(LOAD_PATH, previous_path)
        Base.set_active_project(previous_project)
    end
end

function native_precompile_instance(line, world, resident)
    sig = precompile_signature(line)
    bind_precompile_modules!(sig, resident) || return nothing
    ty = try
        Core.eval(Main, sig)
    catch e
        e isa UndefVarError || e isa TypeError || rethrow()
        return nothing
    end
    return exact_precompile_instance(ty, world, resident)
end

function portable_statement(line)
    startswith(line, "precompile(Tuple{") || return nothing
    # Trace output can name anonymous methods, workload types and native compiler internals.
    occursin(r"#|Main\.|Base\.(?:Compiler|JuliaLowering|JuliaSyntax)\.|\b(?:aarch64|x86_64|linux|darwin|windows)\b", line) &&
        return nothing
    # The trace can print ASCII characters as their raw Char bit patterns.
    line = replace(line, r"Char\(0x[0-7][0-9a-f]000000\)" =>
        text -> repr(Char(parse(UInt8, text[8:9]; base = 16))))
    occursin("Char(", line) && return nothing
    if occursin("typeof(LinearAlgebra.LAPACK.getrf!),", line)
        line = replace(line, "Array{Int64, 1}" => "Vector{LinearAlgebra.BLAS.BlasInt}")
    end
    if occursin("typeof(Dates.adjusthour),", line)
        return line
    end
    line = replace(line, "typeof(Base.mod1), UInt64, " => "typeof(Base.mod1), UInt, ")
    if occursin("Ptr{", line) || occursin(r"typeof\(Base\.(?:getindex|setindex!)\), Memory\{", line)
        line = replace(line, r"\bUInt64\b" => "UInt")
    end
    return replace(line, r"\bInt64\b" => "Int")
end

function qualify_owner(line, mi)
    owner = Base.moduleroot(mi.def.module)
    (owner === Base || owner === Core) && return line
    name = nameof(owner)
    occursin(Regex("\\b$name\\."), line) && return line
    # A library can extend a Base function whose signature only mentions Base types.
    qualified = replace(line, r"\b(?:Base|Core)\." => prefix -> "$name.$prefix"; count = 1)
    line == qualified && error("could not qualify method owner: ", line)
    return qualified
end

function generate(traces, resident)
    world = Base.get_world_counter()
    statements = IdDict{Core.MethodInstance,String}()
    for line in eachline(IOBuffer(ARRAY_PRIORITIES))
        mi = native_precompile_instance(line, world, resident)
        mi === nothing && error("array priority did not resolve: ", line)
        statements[mi] = line
    end
    for raw in sort!(unique!(traces))
        line = portable_statement(raw)
        line === nothing && continue
        mi = native_precompile_instance(line, world, resident)
        mi === nothing && continue
        get!(() -> qualify_owner(line, mi), statements, mi)
    end
    return sort!(collect(values(statements)))
end

function main()
    length(ARGS) <= 1 || error("usage: generate-stdlib-precompile.jl [OUTPUT]")
    output = isempty(ARGS) ? joinpath(@__DIR__, "stdlib-precompile.jl") : only(ARGS)
    traces = mktempdir() do workdir
        return reduce(vcat, (trace_workload(workdir, name) for name in WORKLOADS))
    end
    statements = generate(traces, load_resident_libraries())
    open(output, "w") do io
        foreach(line -> println(io, line), statements)
    end
    println("Wrote ", length(statements), " precompile statements to ", output)
end

abspath(PROGRAM_FILE) == (@__FILE__) && main()
