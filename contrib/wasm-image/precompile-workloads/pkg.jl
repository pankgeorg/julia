# This file is a part of Julia. License is MIT: https://julialang.org/license

import Pkg, Tar

function seed_registry(depot)
    uuid = Base.UUID("31ccbd04-e275-4708-aa49-a2502e239919")
    registry = joinpath(depot, "registries", "LocalRegistry")
    entry = mkpath(joinpath(registry, "LocalSample"))
    write(joinpath(registry, "Registry.toml"), """
        name = "LocalRegistry"
        uuid = "7af484af-8188-4238-9515-48aba59885a5"
        [packages]
        "$uuid" = { name = "LocalSample", path = "LocalSample" }
        """)
    write(joinpath(entry, "Package.toml"), """
        name = "LocalSample"
        uuid = "$uuid"
        repo = "file:///nonexistent"
        """)
    open(joinpath(entry, "Versions.toml"), "w") do versions
        for version in ("1.0.0", "1.1.0")
            mktempdir() do source
                write(joinpath(source, "Project.toml"), """
                    name = "LocalSample"
                    uuid = "$uuid"
                    version = "$version"
                    """)
                write(joinpath(mkpath(joinpath(source, "src")), "LocalSample.jl"),
                    "module LocalSample\nversion() = v\"$version\"\nend\n")
                hash = Tar.tree_hash(seekstart(Tar.create(source, IOBuffer())))
                slug = Base.version_slug(uuid, Base.SHA1(hash))
                destination = joinpath(mkpath(joinpath(depot, "packages", "LocalSample")), slug)
                cp(source, destination)
                println(versions, "[", repr(version), "]\ngit-tree-sha1 = ", repr(hash))
            end
        end
    end
    return nothing
end

if abspath(PROGRAM_FILE) == @__FILE__
    @assert Pkg.OFFLINE_MODE[]
    seed_registry(first(DEPOT_PATH))
    mktempdir() do project
        Pkg.activate(project)
        invokelatest(Pkg.add, Pkg.PackageSpec(name = "LocalSample", version = v"1.0.0"))
        invokelatest(Pkg.status)
        invokelatest(Pkg.instantiate; update_registry = false)
        invokelatest(Pkg.resolve)
        invokelatest(Pkg.update; update_registry = false)
        invokelatest(Pkg.rm, "LocalSample")
        invokelatest(Pkg.add, "LocalSample")
        Pkg.REPLMode.pkgstr("status")
    end
end
