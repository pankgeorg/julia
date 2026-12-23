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
