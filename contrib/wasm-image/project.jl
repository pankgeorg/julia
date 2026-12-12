# This file is a part of Julia. License is MIT: https://julialang.org/license

let project = "/depot/environments/image"
    Base.ACTIVE_PROJECT[] = joinpath(project, "Project.toml")
    push!(empty!(LOAD_PATH), "@", "@stdlib")
    Base._track_dependencies[] = true
    for (name, uuid) in sort!(collect(Base.parsed_toml(Base.ACTIVE_PROJECT[])["deps"]); by=first)
        id = Base.PkgId(Base.UUID(uuid), name)
        Base.identify_package(name) == id || error("project dependency mismatch for ", name)
        Base.require(Main, Symbol(name)) === Base.maybe_root_module(id) ||
            error("failed to load ", id)
        Core.println("image: loaded ", name)
    end
    for (mod, path, size, _, mtime) in Base._require_dependencies
        (size == 0 || mtime == 0.0) || push!(Base._included_files, (mod, path))
    end
    empty!(Base._require_dependencies)
    Base._track_dependencies[] = false
end
