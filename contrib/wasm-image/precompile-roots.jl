# This file is a part of Julia. License is MIT: https://julialang.org/license

function precompile_signature(line)
    ex = Meta.parse(line)
    if Meta.isexpr(ex, :call, 2) && ex.args[1] === :precompile
        sig = ex.args[2]
        Meta.isexpr(sig, :curly) && sig.args[1] === :Tuple && return sig
    end
    error("expected precompile(Tuple{...}): ", line)
end

# A qualified library name denotes the module already in the image.
function bind_precompile_modules!(ex::Expr, resident)
    if ex.head === :. && ex.args[1] isa Symbol
        name = ex.args[1]
        mod = get(resident, name, nothing)
        if mod !== nothing
            ex.args[1] = mod
        elseif name !== :Base && name !== :Core
            return false
        end
    end
    return all(a -> !(a isa Expr) || bind_precompile_modules!(a, resident), ex.args)
end

function precompile_modules()
    return Dict(Symbol(id.name) => mod for (id, mod) in Base.loaded_modules if id.uuid !== nothing)
end

function precompile_owner(mod::Module, resident)
    root = Base.moduleroot(mod)
    return root === Core || root === Base || get(resident, nameof(root), nothing) === root
end

function exact_precompile_instance(sig, world, resident)
    sig isa DataType && sig <: Tuple && isconcretetype(sig) || return nothing
    mi = ccall(:jl_get_compile_hint_specialization, Any, (Any, Csize_t), sig, world)
    if mi isa Core.MethodInstance && mi.specTypes === sig && precompile_owner(mi.def.module, resident)
        return mi
    end
    return nothing
end

function resolve_precompile_roots(file)
    resident = precompile_modules()
    world = Base.get_world_counter()
    roots = Any[]
    skipped = 0
    for line in eachline(file)
        isempty(line) && continue
        sig = precompile_signature(line)
        if !bind_precompile_modules!(sig, resident)
            skipped += 1
            continue
        end
        mi = exact_precompile_instance(Core.eval(Main, sig), world, resident)
        mi === nothing && error("precompile signature does not resolve exactly: ", line)
        push!(roots, mi)
    end
    Core.println("collect: stdlib: ", length(roots), " precompile roots; ", skipped, " skipped for absent libraries")
    return roots
end

function project_precompile_roots(file)
    resident = precompile_modules()
    world = Base.get_world_counter()
    roots = Any[]
    for (number, line) in enumerate(eachline(file))
        line = String(strip(line))
        (isempty(line) || startswith(line, '#')) && continue
        mi = try
            sig = precompile_signature(line)
            bind_precompile_modules!(sig, resident) ?
                exact_precompile_instance(Core.eval(Main, sig), world, resident) : nothing
        catch err
            err isa InterruptException && rethrow()
            nothing
        end
        if mi === nothing
            Core.println(Core.stderr, "image: skipped precompile line ", number, ": ", line)
        else
            Core.println("image: precompile line ", number, ": ", line)
            push!(roots, mi)
        end
    end
    return roots
end
