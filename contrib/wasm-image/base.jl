# This file is a part of Julia. License is MIT: https://julialang.org/license

# The base stage of WasmImageCollect (collector.jl), included into that module by collect.jl for
# that stage only.
#
# Base's own image program, base/sysimg.jl, runs first (run_base). It ends by moving the compiler
# to the latest world (Compiler.set_typeinf_world!), which infers there the compiled code of the
# input image that Base's definitions invalidated, and the image runs the compiler in that world.
# So this stage compiles that code with its closure, and the frontend roots (signatures of the
# Julia-written parser and lowerer, one per line of ROOTS), inferred in the latest world; then the
# input image's compiled code that is still valid in the latest world, again from its kept
# source; then the boxed entries. The input image's compiler runs the inference in its own
# world, where all of its code is compiled.

const INTERPRETER = Core.Intrinsics.pointerref(Core.Intrinsics.cglobal(:jl_fptr_interpret_call_addr, Ptr{Cvoid}), 1, 1)

function foreach_entry(f, mi::Core.MethodInstance)
    ci = isdefined(mi, :cache) ? mi.cache : nothing
    while ci !== nothing
        f(ci::Core.CodeInstance)
        ci = isdefined(ci, :next) ? ci.next : nothing
    end
    return nothing
end

compiled(ci::Core.CodeInstance) = (p = getfield(ci, :invoke, :monotonic); p != C_NULL && p != INTERPRETER)

# Every entry of the image's own code that has compiled code valid in `world` and kept its
# inferred source, as (CodeInstance, inferred source) pairs, and the number of such entries
# without source. An entry with a constant result has no code to compile.
function carried(world::UInt)
    pairs = Any[]; nosource = 0
    foreach_method() do m
        foreach_specialization(m) do mi
            foreach_entry(mi) do ci
                (ci.owner === nothing && compiled(ci) && ci.min_world <= world <= ci.max_world) || return
                src = isdefined(ci, :inferred) ? ci.inferred : nothing
                if src isa String || src isa Core.CodeInfo
                    src = ccall(:jl_uncompress_ir, Any, (Any, Any, Any), m, ci, src)
                    if src isa Core.CodeInfo
                        push!(pairs, ci); push!(pairs, src)
                    end
                elseif src !== nothing
                    nosource += 1
                end
            end
        end
    end
    return pairs, nosource
end

# The specializations whose compiled code is valid in `world` and not in every later one: the
# code Compiler.set_typeinf_world! infers again for its new world.
function invalidated(world::UInt)
    mis = Any[]
    foreach_method() do m
        foreach_specialization(m) do mi
            Compiler.is_compiled_invalidated(mi, world) && push!(mis, mi)
        end
    end
    return mis
end

# The specialization of each signature in `file`, one Julia type expression per line, in the
# latest world. A signature that does not name one specialization exactly is an error.
function resolve_roots(file::String)
    world = ccall(:jl_get_world_counter, UInt, ())
    roots = Any[]
    failures = 0
    for line in eachline(file)
        isempty(line) && continue
        sig = Core.eval(Main, Meta.parse(line))
        mi = ccall(:jl_get_compile_hint_specialization, Any, (Any, Csize_t), sig, world)
        if mi isa Core.MethodInstance && mi.specTypes === sig
            push!(roots, mi)
        else
            failures += 1
            Core.println(Core.stderr, "collect: root does not resolve exactly: ", line)
        end
    end
    failures == 0 || fail(failures, " of ", length(roots) + failures, " roots do not resolve")
    isempty(roots) && fail("no roots in ", file)
    return roots
end

function collect_base(c::Collector, worlds)
    latest = worlds[end]
    roots = invalidated(INPUT_COMPILER_WORLD)
    ninvalidated = length(roots)
    append!(roots, c.methods)
    Core.println("collect: base: ", ninvalidated, " specializations invalidated since the input compiler world, ",
                 length(c.methods), " frontend roots")
    set_compiler_world(INPUT_COMPILER_WORLD)
    pairs, inferred = infer(roots, UInt[latest], c.batch, INPUT_COMPILER_WORLD)
    set_compiler_world(latest)
    carry, nosource = carried(latest)
    Core.println("collect: base: ", div(length(carry), 2), " compiled entries carried, ", nosource,
                 " without source dropped")
    have = IdSet{Any}()
    for x in pairs
        x isa Core.CodeInstance && push!(have, x)
    end
    i = 1
    while i <= length(carry)
        ci = carry[i]
        if !(ci in have)
            push!(have, ci)
            push!(pairs, ci); push!(pairs, carry[i + 1]); push!(inferred, ci)
        end
        i += 2
    end
    return pairs, inferred
end

# Stage base: load the build settings file `args[4]`, run Base's image program `args[5]` with the
# arguments that follow it, then install the collector with the frontend roots of file `args[2]`,
# inferred `args[3]` per batch.
function run_base(args::Vector{String})
    length(args) >= 5 || fail("usage: collect.jl base ROOTS BATCH SETTINGS PROGRAM [ARGUMENTS...]")
    batch = parse_count(args[3])
    program = args[5]
    ccall(:jl_set_type_infer_preserve_ir, Cvoid, (Int8,), 1)
    # The settings are in Base.BuildSettings before the program reads them, as with its
    # --buildsettings argument.
    Base.include(Base.BuildSettings, args[4])
    # The program reads its arguments as the main program's (Base.process_sysimg_args!).
    empty!(Core.ARGS)
    for i in 5:length(args)
        push!(Core.ARGS, args[i])
    end
    Core.include(Main, program)
    roots = Core.invoke_in_world(ccall(:jl_get_world_counter, UInt, ()), resolve_roots, args[2])
    Core.println("collect: base: ", length(roots), " frontend roots resolve")
    install_collector(Collector(:base, roots, batch), true)
    return nothing
end
