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
    WasmImageCollect.record_image_dependencies!()
end
