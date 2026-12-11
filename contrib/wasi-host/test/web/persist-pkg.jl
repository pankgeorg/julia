# This file is a part of Julia. License is MIT: https://julialang.org/license

# Pkg over the persistent mount (cases persist-pkg-*.json): the home
# directory, and so the depot ~/.julia, is a persistent mount.
#
#   persist-pkg.jl add      builds an offline registry and package server
#                           in /tmp (not persistent), adds the registry and
#                           a package with one dependency
#   persist-pkg.jl use      a later session, with no server and Pkg offline:
#                           loads the package and shows the status

import Pkg, Tar

const REGISTRY_UUID = "7af484af-8188-4238-9515-48aba59885a5"
const PACKAGE_UUID = "31ccbd04-e275-4708-aa49-a2502e239919"
const DEPENDENCY_UUID = "381b8ced-daf4-4798-8733-ac63e164f9a4"

step(what) = (println("STEP ", what, " at ", round(time() - T0; digits = 2), " s"); flush(stdout))
const T0 = time()

function pack(source, destination)
    tar = Tar.create(source, IOBuffer())
    seekstart(tar)
    hash = Tar.tree_hash(tar)
    bytes = take!(seekstart(tar))
    bound = ccall((:ZSTD_compressBound, "libzstd"), Csize_t, (Csize_t,), length(bytes))
    compressed = Vector{UInt8}(undef, bound)
    size = ccall((:ZSTD_compress, "libzstd"), Csize_t, (Ptr{UInt8}, Csize_t, Ptr{UInt8}, Csize_t, Cint),
        compressed, bound, bytes, length(bytes), 1)
    size <= bound || error("compression failed")
    mkpath(destination)
    write(joinpath(destination, hash), resize!(compressed, size))
    return hash
end

function package_source(root, name, uuid, version, project_extra, body)
    dir = joinpath(root, name, version)
    mkpath(joinpath(dir, "src"))
    write(joinpath(dir, "Project.toml"), "name = \"$name\"\nuuid = \"$uuid\"\nversion = \"$version\"\n$project_extra")
    write(joinpath(dir, "src", "$name.jl"), "module $name\n$body\nend\n")
    return dir
end

function local_server(root; large = false)
    deps = "WebDependency = \"$DEPENDENCY_UUID\"\n"
    server = joinpath(root, "server")
    package = package_source(root, "WebPackage", PACKAGE_UUID, "0.1.0", "[deps]\n" * deps,
        "using WebDependency\ngreet() = \"hello from \" * WebDependency.name()")
    package_hash = pack(package, joinpath(server, "package", PACKAGE_UUID))
    dependency = package_source(root, "WebDependency", DEPENDENCY_UUID, "1.0.0", "", "name() = \"a stored depot\"")
    dependency_hash = pack(dependency, joinpath(server, "package", DEPENDENCY_UUID))
    registry = joinpath(root, "registry")
    entry = mkpath(joinpath(registry, "W", "WebPackage"))
    dep_entry = mkpath(joinpath(registry, "W", "WebDependency"))
    write(joinpath(registry, "Registry.toml"), """
        name = "WebRegistry"
        uuid = "$REGISTRY_UUID"
        [packages]
        "$PACKAGE_UUID" = { name = "WebPackage", path = "W/WebPackage" }
        "$DEPENDENCY_UUID" = { name = "WebDependency", path = "W/WebDependency" }
        """)
    write(joinpath(entry, "Package.toml"), "name = \"WebPackage\"\nuuid = \"$PACKAGE_UUID\"\nrepo = \"https://127.0.0.1:9/WebPackage.git\"\n")
    write(joinpath(entry, "Versions.toml"), "[\"0.1.0\"]\ngit-tree-sha1 = \"$package_hash\"\n")
    write(joinpath(entry, "Deps.toml"), "[\"0\"]\n" * deps)
    write(joinpath(entry, "Compat.toml"), "[\"0\"]\njulia = \"1\"\nWebDependency = \"1\"\n")
    write(joinpath(dep_entry, "Package.toml"), "name = \"WebDependency\"\nuuid = \"$DEPENDENCY_UUID\"\nrepo = \"https://127.0.0.1:9/WebDependency.git\"\n")
    write(joinpath(dep_entry, "Versions.toml"), "[\"1.0.0\"]\ngit-tree-sha1 = \"$dependency_hash\"\n")
    if large
        open(joinpath(entry, "Package.toml"), "a") do io
            println(io, "#", repeat("x", 256 * 1024))
        end
    end
    registry_hash = pack(registry, joinpath(server, "registry", REGISTRY_UUID))
    write(joinpath(server, "registries"), "/registry/$REGISTRY_UUID/$registry_hash\n")
    return server
end

if ARGS[1] in ("quota", "retry")
    target = joinpath(first(DEPOT_PATH), "registries", "WebRegistry")
    @assert !ispath(target)
    @assert !ispath("/tmp/marker")
    write("/tmp/marker", "session")
    ENV["JULIA_PKG_SERVER"] = Pkg._file_url(local_server("/srv/fixture"; large = true))
    spec = Pkg.RegistrySpec(name = "WebRegistry", uuid = REGISTRY_UUID)
    if ARGS[1] == "quota"
        try
            Pkg.Registry.add(spec)
            error("unpacked registry exceeded quota")
        catch err
            occursin(r"ENOSPC|insufficient disk space", sprint(showerror, err)) || rethrow()
        end
        println("REGISTRY QUOTA")
    else
        @assert stat(tempdir()).device == stat(homedir()).device
        Pkg.Registry.add(spec)
        @assert filesize(joinpath(target, "W", "WebPackage", "Package.toml")) > 256 * 1024
        println("REGISTRY RETRIED")
    end
elseif ARGS[1] == "add"
    server = local_server("/tmp/fixture")
    step("server ready")
    ENV["JULIA_PKG_SERVER"] = Pkg._file_url(server)
    Pkg.Registry.add(Pkg.RegistrySpec(name = "WebRegistry", uuid = REGISTRY_UUID))
    step("registry added")
    Pkg.add("WebPackage")
    step("package added")
    Pkg.status()
    println("DEPOT ", join(readdir(first(DEPOT_PATH)), " "))
    println("ADDED")
elseif ARGS[1] == "use"
    @assert !isdir("/tmp/fixture")
    step("start")
    @eval using WebPackage
    step("loaded")
    @assert WebPackage.greet() == "hello from a stored depot"
    println(WebPackage.greet())
    Pkg.status()
    step("status")
    println("USED")
end
