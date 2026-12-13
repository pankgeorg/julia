# This file is a part of Julia. License is MIT: https://julialang.org/license

# Selection of the code of a WASI bootstrap stage image (see collect.jl, the stage program).
#
# A producer writes its image with --output-unopt-bc and --output-ji. When it exits, the runtime
# calls the installed collector (jl_collect_and_infer_code), which returns the CodeInstances to
# compile with their source, and the order of the image's method caches. A Collector restores the
# input image's collector and compiler world before the image is serialized, so every stage hands
# the next one the same hook and Compiler world.
#
# Every stage gives each method outside Main that has lowered source a boxed entry: compiled code
# for its unspecialized MethodInstance at the generic ABI, from the lowered source, valid in every
# world. Boxed entries come first in the cache order, so each unspecialized MethodInstance's cache
# starts with a callable entry.
#   lowered   only the boxed entries; nothing is inferred.
#   kernel    also every specialization the image holds of the selected methods, inferred with
#             its closure by Compiler's collection step (typeinf_ext_toplevel).
#   compiler  the same for every method outside Main except macros, in batches of roots.
#   base      Base's own image program first, then the code its image runs (base.jl).
# The kernel, compiler and base images keep the inferred source of the code they compile, so a
# later stage can compile that code again without inferring it.
#
# Compiler.collect_and_infer_code selects a specialization only when its cache holds compiled or
# inferred code (enqueue_specialization!). An image written by an earlier stage caches only the
# entries its collector returned, so that rule would select the boxed unspecialized instances and
# none of the other specializations the image holds. A Collector takes every specialization of
# the selected methods instead, normalized as Compiler does (process_method_instance_for_compilation),
# and passes them to the same collection step.
#
# This file uses only Base_compiler.jl's part of Base, which is all the images before Base hold.
module WasmImageCollect

const Compiler = Base.Compiler

const INPUT_COLLECTOR = Core.Intrinsics.pointerref(Core.Intrinsics.cglobal(:jl_collect_and_infer_func, Any), 1, 1)
const INPUT_COMPILER_WORLD = Core.Intrinsics.pointerref(Core.Intrinsics.cglobal(:jl_typeinf_world, UInt), 1, 1)

compiler_world() = Core.Intrinsics.pointerref(Core.Intrinsics.cglobal(:jl_typeinf_world, UInt), 1, 1)
set_compiler_world(w::UInt) = Core.Intrinsics.pointerset(Core.Intrinsics.cglobal(:jl_typeinf_world, UInt), w, 1, 1)

function record_image_dependencies!()
    for (mod, path, size, _, mtime) in Base._require_dependencies
        if size == 0 && mtime == 0.0
            Base.PkgId(mod).uuid === nothing && continue
            dep = Base.binunpack(path)
            dependency = Base.maybe_root_module(dep)
            dependency === nothing && continue
            edges = get!(Vector{Pair{Base.PkgId,Module}}, Base._sysimage_requirements, Base.moduleroot(mod))
            edge = dep => dependency
            edge in edges || push!(edges, edge)
        elseif size != 0 && mtime != 0.0
            push!(Base._included_files, (mod, path))
        end
    end
    empty!(Base._require_dependencies)
    Base._track_dependencies[] = false
end

function fail(parts...)
    Core.println(Core.stderr, "collect: ", parts...)
    throw(ErrorException("WASI stage collection failed"))
end

# Main and its submodules other than Core and Base hold the producer's own code, this collector
# included.
function excluded(m::Method)
    mod = m.module
    while true
        (mod === Core || mod === Base) && return false
        mod === Main && return true
        parent = ccall(:jl_module_parent, Any, (Any,), mod)::Module
        parent === mod && return false
        mod = parent
    end
end

has_lowered_source(m::Method) = isdefined(m, :source) && m.source !== nothing &&
    !isdefined(m, :generator) && ccall(:jl_method_is_macro, Cint, (Any,), m) == 0

function foreach_method(f)
    Base.visit(Core.methodtable) do m
        excluded(m) || f(m)
        return true
    end
    return nothing
end

# Whether `m` is in its method table in `world`: the invoke lookup of its own signature selects it.
# A deleted or replaced method is not, though its cached code can still cover that world.
function method_visible(m::Method, world::UInt)
    mt = isdefined(m, :external_mt) ? m.external_mt : nothing
    lo = Base.RefValue{UInt}(typemin(UInt)); hi = Base.RefValue{UInt}(typemax(UInt))
    match = ccall(:jl_gf_invoke_lookup_worlds, Any, (Any, Any, UInt, Ptr{Csize_t}, Ptr{Csize_t}),
                  m.sig, mt === nothing ? nothing : mt, world, lo, hi)
    return match isa Core.MethodMatch && match.method === m
end

# The worlds, as (first, last), in which `m` is the method its signature selects, given that it is
# in `world`: from the world `m` was defined in to the one before it was replaced or deleted.
function method_worlds(m::Method, world::UInt)
    mt = isdefined(m, :external_mt) ? m.external_mt : nothing
    lo = Base.RefValue{UInt}(typemin(UInt)); hi = Base.RefValue{UInt}(typemax(UInt))
    match = ccall(:jl_gf_invoke_lookup_worlds, Any, (Any, Any, UInt, Ptr{Csize_t}, Ptr{Csize_t}),
                  m.sig, mt === nothing ? nothing : mt, world, lo, hi)
    match isa Core.MethodMatch && match.method === m || return nothing
    return (max(lo[], m.primary_world), hi[])
end

function foreach_specialization(f, m::Method)
    specs = m.specializations
    if specs isa Core.SimpleVector
        for i in 1:length(specs)
            mi = specs[i]
            mi === nothing || f(mi::Core.MethodInstance)
        end
    elseif specs isa Core.MethodInstance
        f(specs)
    end
    return nothing
end

# Whether `file` is `name` or a path that ends in "/" and `name`.
function file_is(file::Symbol, name::String)
    p = ccall(:jl_symbol_name, Ptr{UInt8}, (Any,), file)
    n = 0
    while Core.Intrinsics.pointerref(p + n, 1, 1) != 0x00
        n += 1
    end
    q = ccall(:jl_string_ptr, Ptr{UInt8}, (Any,), name)
    k = Core.sizeof(name)
    k <= n || return false
    for i in 1:k
        Core.Intrinsics.pointerref(p + (n - k + i - 1), 1, 1) == Core.Intrinsics.pointerref(q + (i - 1), 1, 1) || return false
    end
    return k == n || Core.Intrinsics.pointerref(p + (n - k - 1), 1, 1) == 0x2f
end

# The methods that `rows` select. A row is (module, function, file, line) of a method definition.
# It matches the methods of that function defined in that module and file at that line, or the
# only one defined in that file. A row that matches nothing is an error that names the row and
# the lines of its candidates.
function selected_methods(rows)
    methods = Any[]
    failures = 0
    for row in rows
        (modname, fname, file, line) = row::Tuple{String,String,String,Int}
        modsym = Symbol(modname); fsym = Symbol(fname)
        # A type alias such as UInt names the methods of the type it stands for at this width.
        mod = modsym === :Core ? Core : modsym === :Base ? Base : modsym === :Compiler ? Compiler : nothing
        if mod !== nothing && isdefined(mod, fsym)
            v = getglobal(mod, fsym)
            v isa DataType && (fsym = v.name.name)
        end
        candidates = Any[]
        foreach_method() do m
            if m.name === fsym && ccall(:jl_module_name, Any, (Any,), m.module) === modsym && file_is(m.file, file)
                push!(candidates, m)
            end
        end
        chosen = Any[]
        for m in candidates
            (m::Method).line == line && push!(chosen, m)
        end
        isempty(chosen) && length(candidates) == 1 && push!(chosen, candidates[1])
        if isempty(chosen)
            failures += 1
            Core.print(Core.stderr, "collect: no method for ", row, "; candidates at lines:")
            for m in candidates
                Core.print(Core.stderr, " ", (m::Method).line)
            end
            Core.println(Core.stderr)
            continue
        end
        for c in chosen
            known = false
            for m in methods
                m === c && (known = true)
            end
            known || push!(methods, c)
        end
    end
    failures == 0 || fail(failures, " of ", length(rows), " roots select no method")
    return methods
end

# The compileable specializations of `methods` in `world`.
function specializations(methods, world::UInt)
    roots = Any[]
    for m in methods
        foreach_specialization(m) do mi
            mi = Compiler.process_method_instance_for_compilation(mi, world)
            mi === nothing || push!(roots, mi)
        end
    end
    return roots
end

# The runtime pairs the compiler world that install set with the latest world: collect in the
# input image's compiler world and the latest one instead.
function collection_worlds(worlds)
    latest = worlds[end]
    return INPUT_COMPILER_WORLD == latest ? UInt[latest] : UInt[INPUT_COMPILER_WORLD, latest]
end

# Compiler's collection step over `roots`, `batch` roots per call, run in world `run_world` if
# it is not zero. Later calls find the results of earlier ones in the caches. An entry or
# C-callable alias that a later call returns again is kept once, at its first position.
function infer(roots, worlds::Vector{UInt}, batch::Int, run_world::UInt=UInt(0))
    pairs = Any[]; cis = Any[]
    seen = IdSet{Any}(); seenci = IdSet{Any}()
    n = length(roots)
    lo = 1
    while lo <= n
        hi = min(n, lo + batch - 1)
        part = Any[]
        for k in lo:hi
            push!(part, roots[k])
        end
        result = run_world == 0 ? Compiler.typeinf_ext_toplevel(part, worlds, Compiler.TRIM_NO, false) :
            Core.invoke_in_world(run_world, Compiler.typeinf_ext_toplevel, part, worlds, Compiler.TRIM_NO, false)
        codeinfos = result[1]::Vector{Any}
        i = 1
        while i <= length(codeinfos)
            x = codeinfos[i]
            step = x isa Core.CodeInstance ? 2 : 1
            if !(x in seen)
                push!(seen, x)
                for j in i:(i + step - 1)
                    push!(pairs, codeinfos[j])
                end
            end
            i += step
        end
        for c in result[2]::Vector{Any}
            c in seenci && continue
            push!(seenci, c)
            push!(cis, c)
        end
        hi < n && Core.println("collect: ", hi, " of ", n, " roots; ", length(cis), " cache entries")
        lo = hi + 1
    end
    return pairs, cis
end

# The boxed entry of `m`, as (CodeInstance, lowered source), or nothing. It is valid from world
# `min_world` on.
function boxed_entry(m::Method, min_world::UInt=UInt(1))
    has_lowered_source(m) || return nothing
    mi = ccall(:jl_get_unspecialized, Any, (Any,), m)
    mi === nothing && return nothing
    src = ccall(:jl_uncompress_ir, Any, (Any, Ptr{Cvoid}, Any), m, C_NULL, m.source)::Core.CodeInfo
    ci = ccall(:jl_get_method_uninferred, Any, (Any, Any, Csize_t, Csize_t, Any, Any),
               mi, Any, min_world, typemax(UInt), src.debuginfo, Core.svec())::Core.CodeInstance
    return (ci, src)
end

# Append the boxed entry of every method outside Main that is visible in the latest world and
# has none in `have`. The entry of a method defined after the image's compiler world is valid
# from the method's own world on, so that it covers no world in which the method is absent.
function boxed!(codeinfos, cis, have::IdSet{Any})
    n = 0
    world = ccall(:jl_get_world_counter, UInt, ())
    foreach_method() do m
        method_visible(m, world) || return
        entry = boxed_entry(m, method_visible(m, IMAGE_COMPILER_WORLD[]) ? UInt(1) : m.primary_world)
        entry === nothing && return
        (ci, src) = entry
        ci in have && return
        push!(have, ci)
        push!(codeinfos, ci); push!(codeinfos, src); push!(cis, ci)
        n += 1
    end
    return n
end

# The runtime does not mark the object it holds as the collector: this keeps the installed
# collector reachable until restore().
const INSTALLED = Any[]

# The image keeps the input image's collector and the compiler world in force when the
# collector was installed: the input image's, or the one Base's program moved to.
const IMAGE_COMPILER_WORLD = Base.RefValue{UInt}(INPUT_COMPILER_WORLD)
function restore()
    ccall(:jl_set_collect_and_infer_func, Cvoid, (Any,), INPUT_COLLECTOR)
    set_compiler_world(IMAGE_COMPILER_WORLD[])
    empty!(INSTALLED)
    return nothing
end

# Make `collector` the one the runtime calls when it writes the image, in the current world.
function install_collector(collector, keep_inferred_source::Bool)
    keep_inferred_source && ccall(:jl_set_type_infer_preserve_ir, Cvoid, (Int8,), 1)
    IMAGE_COMPILER_WORLD[] = compiler_world()
    push!(INSTALLED, collector)
    ccall(:jl_set_collect_and_infer_func, Cvoid, (Any,), collector)
    set_compiler_world(ccall(:jl_get_world_counter, UInt, ()))
    return nothing
end

struct Collector
    stage::Symbol
    methods::Vector{Any}
    batch::Int
end

function (c::Collector)(worlds, trim, external_linkage, newmodules, mod_array, all, init_order, ext_foreign_cis)
    pairs = Any[]; inferred = Any[]
    if c.stage === :base
        pairs, inferred = collect_base(c, worlds)
    elseif c.stage !== :lowered
        worlds = collection_worlds(worlds)
        methods = c.methods
        if c.stage === :compiler
            methods = Any[]
            foreach_method() do m
                ccall(:jl_method_is_macro, Cint, (Any,), m) == 0 && push!(methods, m)
            end
        end
        roots = specializations(methods, worlds[end])
        Core.println("collect: ", c.stage, ": ", length(methods), " methods, ", length(roots), " roots, ",
                     length(worlds), " worlds")
        isempty(roots) && fail("no specializations to infer")
        pairs, inferred = infer(roots, worlds, c.batch)
    end
    codeinfos = Any[]; cis = Any[]
    have = IdSet{Any}()
    ninferred = 0
    for x in pairs
        if x isa Core.CodeInstance
            push!(have, x)
            ninferred += 1
        end
    end
    c.stage === :lowered || ninferred > 0 || fail("inference returned no code")
    nboxed = boxed!(codeinfos, cis, have)
    nboxed > 0 || fail("no method has lowered source")
    append!(codeinfos, pairs)
    append!(cis, inferred)
    restore()
    Core.println("collect: ", c.stage, ": ", ninferred, " inferred entries, ", length(inferred), " cache entries, ",
                 nboxed, " boxed entries; ", div(length(codeinfos), 2), " entries to compile")
    return Core.svec(codeinfos, cis)
end

function parse_count(s::String)
    p = ccall(:jl_string_ptr, Ptr{UInt8}, (Any,), s)
    k = Core.sizeof(s)
    0 < k < 10 || fail("expected a count, got \"", s, "\"")
    n = 0
    for i in 1:k
        b = Core.Intrinsics.pointerref(p + (i - 1), 1, 1)
        0x30 <= b <= 0x39 || fail("expected a count, got \"", s, "\"")
        n = 10n + Int(b - 0x30)
    end
    n > 0 || fail("expected a positive count")
    return n
end

# Install the collector of stage `args[1]` (lowered, kernel, compiler or base) with its arguments.
function install(args::Vector{String})
    usage = "usage: collect.jl lowered | kernel ROOTS | compiler [BATCH] | base ROOTS BATCH SETTINGS PROGRAM [ARGUMENTS...]"
    isempty(args) && fail(usage)
    stage = Symbol(args[1])
    methods = Any[]
    batch = 500
    if stage === :lowered
        length(args) == 1 || fail(usage)
    elseif stage === :kernel
        length(args) == 2 || fail(usage)
        rows = Core.include(WasmImageCollect, args[2])
        methods = selected_methods(rows)
        Core.println("collect: kernel: ", length(rows), " roots select ", length(methods), " methods")
    elseif stage === :compiler
        length(args) <= 2 || fail(usage)
        length(args) == 2 && (batch = parse_count(args[2]))
    elseif stage === :base
        return run_base(args)
    else
        fail(usage)
    end
    install_collector(Collector(stage, methods, batch), stage !== :lowered)
    return nothing
end

end
