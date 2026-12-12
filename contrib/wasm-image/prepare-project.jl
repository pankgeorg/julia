# This file is a part of Julia. License is MIT: https://julialang.org/license

using TOML
using Base: UUID, SHA1

function inspect_package(name, source, libraries, trees)
    isfile(joinpath(source, "deps", "build.jl")) && println(stderr, name, ": deps/build.jl cannot run on WASI")
    for file in ("Artifacts.toml", "JuliaArtifacts.toml")
        path = joinpath(source, file)
        isfile(path) || continue
        for (key, spec) in TOML.parsefile(path)
            if spec isa Vector || haskey(spec, "os") || haskey(spec, "arch")
                println(stderr, name, ": platform artifact ", key, " requires WASI support")
            else
                println(stderr, name, ": portable artifact ", key)
                hash = string(SHA1(spec["git-tree-sha1"]))
                trees[hash] = get(trees, hash, true) && get(spec, "lazy", false)
            end
        end
    end
    seen = Set{String}()
    for dir in ("src", "ext")
        isdir(joinpath(source, dir)) || continue
        for (root, _, files) in walkdir(joinpath(source, dir)), file in files
            endswith(file, ".jl") || continue
            text = read(joinpath(root, file), String)
            for pattern in (r"\bccall\s*\(\s*\(\s*[^,()]+,\s*\"?([\w./-]+)",
                            r"@ccall\s+\"?([\w./-]+?)\"?\.\w+\s*\(")
                for m in eachmatch(pattern, text)
                    lib = m.captures[1]
                    last(split(lib, '.')) in libraries && continue
                    lib in seen || println(stderr, name, ": check unlinked ccall library ", lib, " in ", file)
                    push!(seen, lib)
                end
            end
        end
    end
end

function prepare(project, data, destination, libs...)
    manifest = TOML.parsefile(joinpath(project, "Manifest.toml"))
    deps = get(TOML.parsefile(joinpath(project, "Project.toml")), "deps", Dict())
    isempty(deps) && error("expected project dependencies in [deps]")
    target = VersionNumber(strip(read(joinpath(data, "VERSION"), String)))
    stdlib = joinpath(data, "stdlib", "v$(target.major).$(target.minor)")
    Base.thispatch(VERSION) == Base.thispatch(target) || error("use host Julia ", target)
    get(manifest, "julia_version", "") == string(target) || error("re-resolve the manifest with Julia ", target)
    startswith(get(manifest, "manifest_format", ""), "2.") || error("expected a v2 manifest")
    entries = get(manifest, "deps", Dict())
    for (name, uuid) in deps
        any(e -> e["uuid"] == uuid, get(entries, name, [])) || error("missing manifest entry for ", name)
    end
    trees = Dict{String,Bool}()
    copies = Dict{String,String}()
    libraries = Set(["libc", "liblibc", "libjulia", "libjulia-internal", ("lib" .* libs)...])
    for (name, records) in sort!(collect(entries); by=first), entry in records
        Base.isidentifier(name) || error("invalid package name ", name)
        haskey(entry, "path") && error("replace path dependency ", name, " with a pinned tree")
        uuid = UUID(entry["uuid"])
        if !haskey(entry, "git-tree-sha1")
            file = joinpath(stdlib, name, "Project.toml")
            isfile(file) && UUID(TOML.parsefile(file)["uuid"]) == uuid ||
                error("no pinned tree or installed standard library for ", name)
            continue
        end
        slug = Base.version_slug(uuid, SHA1(entry["git-tree-sha1"]))
        relative = joinpath("packages", name, slug)
        paths = filter(isdir, joinpath.(DEPOT_PATH, relative))
        isempty(paths) && error("missing ", relative, " in depot; instantiate the project on the host first")
        metadata = joinpath(first(paths), "Project.toml")
        if isfile(metadata)
            info = TOML.parsefile(metadata)
            UUID(info["uuid"]) == uuid && info["name"] == name || error("mismatched source for ", name)
        end
        copies[relative] = first(paths)
        inspect_package(name, first(paths), libraries, trees)
    end
    for (hash, lazy) in trees
        relative = joinpath("artifacts", hash)
        paths = filter(isdir, joinpath.(DEPOT_PATH, relative))
        if isempty(paths)
            lazy && continue
            error("missing ", relative, " in depot")
        end
        copies[relative] = first(paths)
    end
    println("image: ", length(deps), " direct dependencies, ", length(entries), " manifest names")
    isempty(destination) && return
    env = mkpath(joinpath(destination, "environments", "image"))
    for file in ("Project.toml", "Manifest.toml", "LocalPreferences.toml")
        path = joinpath(project, file)
        isfile(path) && cp(path, joinpath(env, file))
    end
    for (relative, source) in copies
        dest = joinpath(destination, relative)
        mkpath(dirname(dest))
        cp(source, dest)
    end
end

prepare(ARGS...)
