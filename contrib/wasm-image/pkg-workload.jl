# This file is a part of Julia. License is MIT: https://julialang.org/license

let m = Module()
    Core.eval(m, quote
        import Pkg, Tar, Downloads, Artifacts, Random, SHA

        const REGISTRY_UUID = "7af484af-8188-4238-9515-48aba59885a5"
        const PACKAGE_UUID = "31ccbd04-e275-4708-aa49-a2502e239919"

        function pack(source, destination)
            tar = Tar.create(source, IOBuffer())
            seekstart(tar)
            hash = Tar.tree_hash(tar)
            seekstart(tar)
            bytes = take!(tar)
            bound = ccall((:ZSTD_compressBound, "libzstd"), Csize_t, (Csize_t,), length(bytes))
            compressed = Vector{UInt8}(undef, bound)
            size = ccall((:ZSTD_compress, "libzstd"), Csize_t,
                (Ptr{UInt8}, Csize_t, Ptr{UInt8}, Csize_t, Cint),
                compressed, bound, bytes, length(bytes), 1)
            size <= bound || error("could not compress the workload tarball")
            dest = joinpath(destination, hash)
            mkpath(destination)
            write(dest, resize!(compressed, size))
            return hash, dest
        end

        function package_source(root, name, uuid, version, project_extra)
            dir = joinpath(root, name, version)
            mkpath(joinpath(dir, "src"))
            write(joinpath(dir, "Project.toml"), """
                name = "$name"
                uuid = "$uuid"
                version = "$version"
                $project_extra
                """)
            write(joinpath(dir, "src", "$name.jl"), "module $name\nend\n")
            return dir
        end

        function local_server(root)
            dependency = "381b8ced-daf4-4798-8733-ac63e164f9a4"
            deps = "WorkloadDependency = \"$dependency\"\n"
            package = package_source(root, "ImageWorkload", PACKAGE_UUID, "0.1.0", "[deps]\n" * deps)
            server = joinpath(root, "server")
            package_hash, archive = pack(package, joinpath(server, "package", PACKAGE_UUID))
            registry = joinpath(root, "registry")
            entry = mkpath(joinpath(registry, "I", "ImageWorkload"))
            dep_entry = mkpath(joinpath(registry, "W", "WorkloadDependency"))
            write(joinpath(registry, "Registry.toml"), """
                name = "ImageRegistry"
                uuid = "$REGISTRY_UUID"
                description = "Offline image workload"
                [packages]
                "$PACKAGE_UUID" = { name = "ImageWorkload", path = "I/ImageWorkload" }
                "$dependency" = { name = "WorkloadDependency", path = "W/WorkloadDependency" }
                """)
            write(joinpath(entry, "Package.toml"), """
                name = "ImageWorkload"
                uuid = "$PACKAGE_UUID"
                repo = $(repr(Pkg._file_url(package)))
                """)
            write(joinpath(entry, "Versions.toml"), """
                ["0.1.0"]
                git-tree-sha1 = "$package_hash"
                """)
            write(joinpath(entry, "Deps.toml"), "[\"0\"]\n" * deps)
            write(joinpath(entry, "Compat.toml"), """
                ["0"]
                julia = "1"
                WorkloadDependency = "1.0.0 - 1.0"
                """)
            write(joinpath(dep_entry, "Package.toml"), """
                name = "WorkloadDependency"
                uuid = "$dependency"
                repo = $(repr(Pkg._file_url(joinpath(root, "WorkloadDependency"))))
                """)
            open(joinpath(dep_entry, "Versions.toml"), "w") do versions
                for version in ("1.0.0", "1.1.0")
                    source = package_source(root, "WorkloadDependency", dependency, version, "")
                    hash, _ = pack(source, joinpath(server, "package", dependency))
                    println(versions, "[", repr(version), "]\ngit-tree-sha1 = ", repr(hash))
                end
            end
            registry_hash, _ = pack(registry, joinpath(server, "registry", REGISTRY_UUID))
            write(joinpath(server, "registries"), "/registry/$REGISTRY_UUID/$registry_hash\n")
            return server, package, package_hash, archive
        end

        function exercise(root)
            server, package, package_hash, archive = local_server(root)
            withenv(
                "JULIA_PKG_SERVER" => Pkg._file_url(server),
                "JULIA_PKG_UNPACK_REGISTRY" => "false",
                "JULIA_PKG_PRECOMPILE_AUTO" => "0",
                "JULIA_PKG_REGISTRY_CACHE" => "true",
                "JULIA_PKG_RESOLVER" => "sat",
                "JULIA_PKG_TELEMETRY" => "false",
                "DO_NOT_TRACK" => "1",
                "TMPDIR" => root,
            ) do
                project = mkpath(joinpath(root, "project"))
                write(joinpath(project, "Project.toml"), "[deps]\n")
                Pkg.activate(project)
                Pkg.Registry.add(Pkg.RegistrySpec(name = "ImageRegistry", uuid = REGISTRY_UUID))
                registry = joinpath(first(DEPOT_PATH), "registries", "ImageRegistry.tar.zst")
                @assert isfile(registry)
                Pkg.PlatformEngines.unpack(registry, mkpath(joinpath(root, "unpacked")))
                @assert isfile(joinpath(root, "unpacked", "Registry.toml"))
                Pkg.add("ImageWorkload")
                @assert Base.locate_package(Base.PkgId(Base.UUID(PACKAGE_UUID), "ImageWorkload")) !== nothing
                @assert !isempty(readdir(joinpath(first(DEPOT_PATH), "registries", ".cache")))

                Base.rm(joinpath(project, "Manifest.toml"))
                Pkg.resolve()
                Pkg.instantiate()
                Pkg.status()
                Pkg.rm("ImageWorkload")
                Pkg.develop(path = package)

                artifacts = joinpath(project, "Artifacts.toml")
                write(artifacts, """
                    [workload]
                    git-tree-sha1 = "$package_hash"

                    [[workload.download]]
                    url = $(repr(Pkg._file_url(archive)))
                    sha256 = "$(bytes2hex(open(SHA.sha256, archive)))"
                    """)
                Pkg.Artifacts.ensure_artifact_installed("workload", artifacts)
            end
        end

        function workload()
            project = Base.ACTIVE_PROJECT[]
            rng = copy(Random.default_rng())
            refs = (Pkg.UPDATED_REGISTRY_THIS_SESSION, Pkg.OFFLINE_MODE, Pkg.PREV_ENV_PATH,
                Pkg._auto_gc_enabled, Pkg.Types.STDLIB, Pkg.API.saved_initial_snapshot,
                Artifacts.ARTIFACT_OVERRIDES, Base.Filesystem.TEMP_CLEANUP_MAX,
                Downloads.DOWNLOADER, Downloads.EASY_HOOK)
            values = map(getindex, refs)
            toml_caches = (Pkg.Types.TOML_CACHE, Pkg.Registry.TOML_CACHE)
            parsers = map(cache -> deepcopy(cache.p), toml_caches)
            tables = (DEPOT_PATH, LOAD_PATH, Pkg.Registry.REGISTRY_CACHE, Pkg.API.undo_entries,
                Pkg.Types.TOML_CACHE.d, Pkg.Registry.TOML_CACHE.d, Pkg.API._ACTIVATE_WARNED_LOADED,
                Pkg.Types.RECORDED_MANIFEST_USAGE, Pkg.Types.UPGRADABLE_STDLIBS_UUIDS,
                Pkg.DEPOT_LAST_GC_TIMESTAMPS, Pkg.Operations.SELECTOR_CACHE,
                Downloads.Curl.MULTIS, Base.Filesystem.TEMP_CLEANUP)
            copies = map(copy, tables)
            try
                parent = isdir(tempdir()) ? tempdir() : "/"
                mktempdir(parent) do root
                    push!(empty!(DEPOT_PATH), mkpath(joinpath(root, "depot")))
                    push!(empty!(LOAD_PATH), "@", "@stdlib")
                    Pkg.UPDATED_REGISTRY_THIS_SESSION[] = false
                    Pkg.OFFLINE_MODE[] = false
                    Pkg._auto_gc_enabled[] = false
                    Artifacts.ARTIFACT_OVERRIDES[] = nothing
                    Downloads.EASY_HOOK[] = nothing
                    downloader = Downloads.Downloader(; grace = 0)
                    Downloads.DOWNLOADER[] = downloader
                    try
                        exercise(root)
                    finally
                        Downloads.Curl.done!(downloader.multi)
                    end
                end
            finally
                for (ref, value) in zip(refs, values)
                    ref[] = value
                end
                for (table, saved) in zip(tables, copies)
                    if table isa AbstractDict
                        merge!(empty!(table), saved)
                    elseif table isa AbstractSet
                        union!(empty!(table), saved)
                    else
                        append!(empty!(table), saved)
                    end
                end
                for (cache, parser) in zip(toml_caches, parsers)
                    for field in 1:fieldcount(typeof(parser))
                        setfield!(cache.p, field, getfield(parser, field))
                    end
                end
                Base.set_active_project(project)
                copy!(Random.default_rng(), rng)
            end
            return nothing
        end
    end)
    Base.invokelatest(Core.eval(m, :workload))
end
