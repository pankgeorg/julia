# This file is a part of Julia. License is MIT: https://julialang.org/license

using TOML, Pkg, Artifacts
using Base: UUID, SHA1

function inspect_package(name, source, libraries, trees, platform, problems)
    isfile(joinpath(source, "deps", "build.jl")) && println(stderr, name, ": deps/build.jl cannot run on WASI")
    for file in ("JuliaArtifacts.toml", "Artifacts.toml")
        path = joinpath(source, file)
        isfile(path) || continue
        bindings = TOML.parsefile(path)
        for (key, spec) in bindings
            if spec isa Dict && (haskey(spec, "os") || haskey(spec, "arch"))
                bindings[key] = [spec]
            end
            meta = artifact_meta(key, bindings, path; platform)
            if isnothing(meta)
                push!(problems, "$name: unsupported artifact $key, no binding for $(Base.BinaryPlatforms.arch(platform))-wasi")
                continue
            end
            kind = bindings[key] isa Vector ? "target" : "portable"
            println(stderr, name, ": ", kind, " artifact ", key)
            hash = string(SHA1(meta["git-tree-sha1"]))
            trees[hash] = get(trees, hash, true) && get(meta, "lazy", false)
        end
        break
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

function source_depots(path)
    isempty(path) && return String[]
    depots = String[]
    startswith(path, ':') && push!(depots, joinpath(homedir(), ".julia"))
    for dir in eachsplit(path, ':')
        isempty(dir) ? Base.append_bundled_depot_path!(depots) : push!(depots, expanduser(dir))
    end
    return depots
end

function prepare(project, data, destination, lookup, arch, adapted, libs...)
    depots = source_depots(lookup)
    platform = Base.BinaryPlatforms.Platform(arch, "wasi")
    manifest = Pkg.Types.read_manifest(joinpath(project, "Manifest.toml"))
    deps = Pkg.Types.read_project(joinpath(project, "Project.toml")).deps
    isempty(deps) && error("expected project dependencies in [deps]")
    target = VersionNumber(strip(read(joinpath(data, "VERSION"), String)))
    stdlib = joinpath(data, "stdlib", "v$(target.major).$(target.minor)")
    Base.thispatch(VERSION) == Base.thispatch(target) || error("use host Julia ", target)
    manifest.julia_version == target || error("re-resolve the manifest with Julia ", target)
    manifest.manifest_format.major == 2 || error("expected a v2 manifest")
    for (name, uuid) in deps
        haskey(manifest, uuid) && manifest[uuid].name == name || error("missing manifest entry for ", name)
    end
    resident = split(read(joinpath(@__DIR__, "stdlib-full.txt"), String))
    problems = String[]
    trees = Dict{String,Bool}()
    copies = Dict{String,String}()
    libraries = Set(["libc", "liblibc", "libjulia", "libjulia-internal", ("lib" .* libs)...])
    for (uuid, entry) in sort!(collect(manifest); by=p -> p.second.name)
        name = entry.name
        Base.isidentifier(name) || error("invalid package name ", name)
        isnothing(entry.path) || error("replace path dependency ", name, " with a pinned tree")
        if isnothing(entry.tree_hash)
            file = joinpath(stdlib, name, "Project.toml")
            isfile(file) || error("no pinned tree or installed standard library for ", name)
            info = TOML.parsefile(file)
            UUID(info["uuid"]) == uuid || error("standard library UUID mismatch for ", name)
            version = VersionNumber(info["version"])
            isnothing(entry.version) || entry.version == version ||
                error(name, ": manifest pins ", entry.version, ", installed standard library is ", version)
            continue
        end
        name in resident && error(name, ": pinned tree would be shadowed by a resident standard library")
        relative = joinpath("packages", name, Base.version_slug(uuid, entry.tree_hash))
        paths = filter(isdir, joinpath.(depots, relative))
        isempty(paths) && error("missing ", relative, " in depot; instantiate the project on the host first")
        source = first(paths)
        metadata = joinpath(source, "Project.toml")
        if isfile(metadata)
            info = TOML.parsefile(metadata)
            UUID(info["uuid"]) == uuid && info["name"] == name || error("mismatched source for ", name)
            isnothing(entry.version) || VersionNumber(info["version"]) == entry.version ||
                error(name, ": source version differs from manifest ", entry.version)
        end
        actual = SHA1(Pkg.GitTools.tree_hash(source))
        actual == entry.tree_hash ||
            push!(problems, "$name: tree hash mismatch, manifest $(entry.tree_hash), depot $actual")
        copies[relative] = source
        inspect_package(name, source, libraries, trees, platform, problems)
    end
    if !isempty(problems)
        for problem in problems
            println(stderr, problem)
        end
        adapted == "yes" || error("restore pinned sources and supply WASI artifacts, or use --allow-adapted for a deliberately adapted project")
        println(stderr, "image: adapted project, UNVERIFIED against the manifest and target artifact requirements")
    end
    for (hash, lazy) in trees
        relative = joinpath("artifacts", hash)
        paths = filter(isdir, joinpath.(depots, relative))
        if isempty(paths)
            lazy && continue
            error("missing ", relative, " in depot")
        end
        copies[relative] = first(paths)
    end
    println("image: ", length(deps), " direct dependencies, ", length(manifest), " manifest entries")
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

try
    prepare(ARGS...)
catch err
    err isa InterruptException && rethrow()
    print(stderr, "julia-wasm-image: ")
    showerror(stderr, err)
    println(stderr)
    exit(1)
end
