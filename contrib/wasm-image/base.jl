# This file is a part of Julia. License is MIT: https://julialang.org/license

# The base stage of WasmImageCollect (collector.jl), included into that module by collect.jl for
# that stage only.
#
# Base's own image program, base/sysimg.jl, runs first (run_base). It ends by moving the compiler
# to the latest world (Compiler.set_typeinf_world!), and the image runs the compiler in that hook
# world. Base's definitions invalidated part of the input image's compiled code, the compiler's
# own included: what that code covers ends before the hook world. So this stage infers for the
# hook world and the latest one that code with its closure, the frontend's specializations the
# image holds and the frontend roots (signatures of the Julia-written parser and lowerer, one per
# line of ROOTS); then it carries the input image's compiled code that is valid in both worlds,
# again from its kept source; then the boxed entries. The input image's compiler runs the
# inference in its own world, where all of its code is compiled. A root is inferred for those of
# the two worlds in which its method is visible (method_visible). An entry valid in one of them
# where its method is not visible is narrowed to the worlds in which the method is (method_worlds),
# and dropped if it is then valid in neither: code of a method Base deletes, such as the bootstrap
# Pair constructor, is not kept; code of a method defined after the hook world, such as a standard
# library's, is valid from that method's world on; code of a method replaced or deleted after the
# hook world is valid up to the world before that.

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

# Every entry of the image's own code that has compiled code valid in every world from `lo` to
# `hi` and kept its inferred source, as (CodeInstance, inferred source) pairs, and the number of
# such entries without source. An entry with a constant result has no code to compile.
function carried(lo::UInt, hi::UInt)
    pairs = Any[]; nosource = 0
    foreach_method() do m
        foreach_specialization(m) do mi
            foreach_entry(mi) do ci
                (ci.owner === nothing && compiled(ci) && ci.min_world <= lo && hi <= ci.max_world) || return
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

# The frontend modules, Base.JuliaSyntax and Base.JuliaLowering, once Base defines them.
const FRONTEND = Any[]

function in_frontend(mod::Module)
    while true
        for f in FRONTEND
            mod === f && return true
        end
        parent = ccall(:jl_module_parent, Any, (Any,), mod)::Module
        parent === mod && return false
        mod = parent
    end
end

function mentions_frontend(@nospecialize(t), depth::Int)
    depth > 8 && return false
    t isa Union && return mentions_frontend(t.a, depth + 1) || mentions_frontend(t.b, depth + 1)
    t isa UnionAll && return mentions_frontend(t.body, depth + 1)
    t isa DataType || return false
    in_frontend(t.name.module) && return true
    for p in t.parameters
        mentions_frontend(p, depth + 1) && return true
    end
    return false
end

# The frontend's specializations the image holds, normalized for compilation in `world`: those of
# the frontend's own methods and those of other methods over its types. Base's build lowers with
# the frontend once it is active and runs the frontend's own build workload, which covers
# generated functions, so these are the specializations a native build compiles for it.
function frontend_specializations(world::UInt)
    mis = Any[]
    foreach_method() do m
        own = in_frontend(m.module)
        foreach_specialization(m) do mi
            (own || mentions_frontend(mi.specTypes, 0)) || return
            mi = Compiler.process_method_instance_for_compilation(mi, world)
            mi === nothing || push!(mis, mi)
        end
    end
    return mis
end

# Whether the method of a MethodInstance or CodeInstance is visible in every world of `worlds`.
function visible(@nospecialize(x), worlds::Vector{UInt})
    mi = x isa Core.CodeInstance ? Base.get_ci_mi(x) : x::Core.MethodInstance
    m = mi.def
    m isa Method || return true
    for w in worlds
        method_visible(m, w) || return false
    end
    return true
end

# Whether the method of entry `ci` is visible in every world of `worlds` in which `ci` is valid.
function visible_where_valid(ci::Core.CodeInstance, worlds::Vector{UInt})
    m = Base.get_ci_mi(ci).def
    m isa Method || return true
    for w in worlds
        ci.min_world <= w <= ci.max_world || continue
        method_visible(m, w) || return false
    end
    return true
end

# Whether entry `ci` is kept for `worlds`. An entry valid in a world of `worlds` where its method is
# not visible is first narrowed to the worlds in which that method is, as found from a world of
# `worlds` in which both are valid; it is kept if there is one. NARROWED counts the entries narrowed.
const NARROWED = Base.RefValue{Int}(0)
function keep_entry!(ci::Core.CodeInstance, worlds::Vector{UInt})
    visible_where_valid(ci, worlds) && return true
    m = Base.get_ci_mi(ci).def::Method
    for w in worlds
        ci.min_world <= w <= ci.max_world || continue
        r = method_worlds(m, w)
        r === nothing && continue
        setfield!(ci, :min_world, max(ci.min_world, r[1]), :monotonic)
        setfield!(ci, :max_world, min(ci.max_world, r[2]), :monotonic)
        NARROWED[] += 1
        return true
    end
    return false
end

# Append to `pairs` and `inferred` the entries of `p` and `i` that they do not hold yet.
function append_new!(pairs, inferred, p, i)
    seen = IdSet{Any}()
    for x in pairs
        x isa Core.CodeInstance && push!(seen, x)
    end
    k = 1
    while k <= length(p)
        x = p[k]
        step = x isa Core.CodeInstance ? 2 : 1
        if !(x isa Core.CodeInstance && x in seen)
            for j in k:(k + step - 1)
                push!(pairs, p[j])
            end
        end
        k += step
    end
    seenci = IdSet{Any}(inferred)
    for ci in i
        ci in seenci || push!(inferred, ci)
    end
    return nothing
end

const LLVMCALL = Core.Intrinsics.llvmcall

# Whether statement `x` of lowered `code` calls llvmcall: the intrinsic, or ccall with the
# llvmcall convention.
function calls_llvmcall(code::Vector{Any}, @nospecialize(x))
    x isa Expr || return false
    if x.head === :call && !isempty(x.args)
        f = x.args[1]
        f isa Core.SSAValue && (f = code[f.id])
        f isa GlobalRef && isdefined(f.mod, f.name) && (f = getglobal(f.mod, f.name))
        f === LLVMCALL && return true
    elseif x.head === :foreigncall && length(x.args) >= 5
        c = x.args[5]
        c isa QuoteNode && (c = c.value)
        (c === :llvmcall || (c isa Tuple && !isempty(c) && c[1] === :llvmcall)) && return true
    end
    for a in x.args
        calls_llvmcall(code, a) && return true
    end
    return false
end

# The signature of the specialization a call of a method of concrete signature `sig` reaches:
# dispatch matches a type argument by egality, so each `Type{T}` parameter becomes `Core.TypeEgal{T}`.
# Compiled callers reach the specialization of `sig` itself.
function call_signature(sig::DataType)
    ps = Any[Base.isType(p) ? Core.TypeEgal{Base.type_parameter(p)} : p for p in sig.parameters]
    return Tuple{ps...}
end

# Whether every call of `m` specializes on `m.sig` itself: no type variables, and each argument
# type is a leaf type or the type of one type.
function single_specialization(m::Method)
    sig = m.sig
    sig isa DataType || return false
    for p in sig.parameters
        (isconcretetype(p) || (Base.isType(p) && !Base.has_free_typevars(p))) || return false
    end
    return true
end

# The interpreter cannot run a body that calls llvmcall, so a command without a compiler runs such
# a method only from code the image holds for it. Each such method visible in world `latest`
# whose signature names its only specialization has that specialization compiled, whether or not
# the build called it. A method with type variables is compiled only for the specializations its
# compiled callers or the stage's other roots reach.
function llvmcall_specializations(latest::UInt)
    roots = Any[]
    foreach_method() do m
        (has_lowered_source(m) && single_specialization(m) && method_visible(m, latest)) || return
        code = Base.uncompressed_ast(m).code
        found = false
        for x in code
            found = calls_llvmcall(code, x)
            found && break
        end
        found || return
        sig = call_signature(m.sig)
        for tt in (sig === m.sig ? (sig,) : (m.sig, sig))
            mi = Compiler.specialize_method(m, tt, Core.svec())
            mi = Compiler.process_method_instance_for_compilation(mi, latest)
            mi === nothing || push!(roots, mi)
        end
    end
    return roots
end

# The image runs the compiler in the world Base's program moved it to (the hook world) and its
# callers in the latest one. Its code must be compiled for both: the input image's compiled code
# that Base's definitions invalidated, the frontend's specializations and the frontend roots are
# inferred again for both worlds, by the input image's compiler in its own world.
function collect_base(c::Collector, worlds)
    latest = worlds[end]
    hook = IMAGE_COMPILER_WORLD[]
    targets = hook == latest ? UInt[latest] : UInt[hook, latest]
    roots = Any[]
    for mi in invalidated(INPUT_COMPILER_WORLD)
        visible(mi, targets) && push!(roots, mi)
    end
    ninvalidated = length(roots)
    front = 0
    for mi in frontend_specializations(latest)
        visible(mi, targets) || continue
        push!(roots, mi)
        front += 1
    end
    append!(roots, c.methods)
    Core.println("collect: base: ", ninvalidated, " specializations invalidated since the input compiler world, ",
                 front, " frontend specializations, ", length(c.methods), " frontend roots; worlds ",
                 hook, " and ", latest)
    if isdefined(WasmImageCollect, :held_specializations)
        held = held_specializations(targets)
        append!(roots, held)
        Core.println("collect: base: ", length(held), " held specializations")
    end
    llvm = llvmcall_specializations(latest)
    append!(roots, llvm)
    Core.println("collect: base: ", length(llvm), " specializations of methods that call llvmcall")
    # A root whose method is visible in only one of the two worlds (defined after the hook world,
    # or replaced or deleted after it) is inferred for that world alone.
    # A C-callable root, (return type, signature), has the worlds of the method its signature
    # selects in the latest world.
    both = Any[]; late = Any[]; early = Any[]
    for x in roots
        mi = x isa Core.SimpleVector ? Compiler.specialize_method(Base._which(x[2]; world=latest)) : x
        if visible(mi, targets)
            push!(both, x)
        elseif visible(mi, UInt[latest])
            push!(late, x)
        elseif visible(mi, UInt[hook])
            push!(early, x)
        end
    end
    Core.println("collect: base: ", length(both), " roots for both worlds, ", length(late), " for the latest only, ",
                 length(early), " for the hook world only")
    set_compiler_world(INPUT_COMPILER_WORLD)
    pairs, inferred = infer(both, copy(targets), c.batch, INPUT_COMPILER_WORLD)
    for (part, w) in ((late, latest), (early, hook))
        isempty(part) && continue
        p, i = infer(part, UInt[w], c.batch, INPUT_COMPILER_WORLD)
        append_new!(pairs, inferred, p, i)
    end
    set_compiler_world(latest)
    carry, nosource = carried(hook, latest)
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
    # Inference and the carried caches can hold code valid in a world where its method is not
    # visible: inference's validity covers the specialization's assumptions, not its method's
    # lifetime. Such code is narrowed to the method's worlds, or dropped if that leaves none (the
    # deleted bootstrap Pair constructor).
    kept = Any[]; dropped = 0
    i = 1
    while i <= length(pairs)
        x = pairs[i]
        step = x isa Core.CodeInstance ? 2 : 1
        if !(x isa Core.CodeInstance) || keep_entry!(x, targets)
            for j in i:(i + step - 1)
                push!(kept, pairs[j])
            end
        else
            dropped += 1
        end
        i += step
    end
    keptci = Any[]
    for ci in inferred
        keep_entry!(ci, targets) && push!(keptci, ci)
    end
    Core.println("collect: base: ", NARROWED[], " entries narrowed to their method's worlds, ", dropped,
                 " entries valid only where their method is not visible dropped")
    return kept, keptci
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
    latest = ccall(:jl_get_world_counter, UInt, ())
    push!(FRONTEND, Core.invoke_in_world(latest, getglobal, Base, :JuliaSyntax))
    push!(FRONTEND, Core.invoke_in_world(latest, getglobal, Base, :JuliaLowering))
    roots = Core.invoke_in_world(latest, resolve_roots, args[2])
    Core.println("collect: base: ", length(roots), " frontend roots resolve")
    install_collector(Collector(:base, roots, batch), true)
    return nothing
end
