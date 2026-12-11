# This file is a part of Julia. License is MIT: https://julialang.org/license

using Dates, FileWatching, LibGit2, Pkg, Random, TOML

const project = "/home/project"
const registry_uuid = Base.UUID("7a1b8c1e-1111-4a2b-9c3d-0000000000ff")
const registry = joinpath(first(DEPOT_PATH), "registries", "BrowserRegistry.toml")

function install_packages()
    @assert time() > 1_700_000_000
    @assert rand(RandomDevice(), UInt64) != rand(RandomDevice(), UInt64)
    lockfile = joinpath(first(DEPOT_PATH), "fixture.pid")
    FileWatching.mkpidlock(lockfile) do
        @assert isfile(lockfile)
    end
    @assert !isfile(lockfile)
    println("clock, entropy and pid lock")

    Pkg.activate(project)
    Pkg.Registry.add(Pkg.RegistrySpec(uuid=registry_uuid))
    old = TOML.parsefile(registry)["git-tree-sha1"]
    @assert Downloads.request(endpoint * "/advance"; method="GET").status == 200
    Pkg.Registry.update(; update_cooldown=Second(0))
    @assert TOML.parsefile(registry)["git-tree-sha1"] != old
    println("compressed registry updated")

    Pkg.add(["BrowserLeaf", "BrowserArtifact", "BrowserUnmirrored"])
end

install_packages()
using BrowserLeaf, BrowserArtifact, BrowserUnmirrored

function check_packages()
    @assert BrowserLeaf.version() == v"0.2.0"
    for (mod, contents) in ((BrowserArtifact, "from an artifact\n"),
                            (BrowserUnmirrored, "from an unmirrored artifact\n"))
        metadata = joinpath(pkgdir(mod), "Artifacts.toml")
        hash = Pkg.Artifacts.artifact_hash("payload", metadata)
        installed = Pkg.Artifacts.artifact_path(hash)
        @assert read(joinpath(installed, "message.txt"), String) == contents
    end
    println("Pkg.add and import, mirrored and unmirrored artifacts")

    Pkg.precompile()
    @assert Base.download(endpoint * "/body") |> isfile
    println("Pkg.precompile and Base.download returned")

    git_failure = try
        LibGit2.clone(endpoint * "/missing.git", "/home/git-clone")
        nothing
    catch error
        error
    end
    @assert git_failure isa LibGit2.GitError
    println("LibGit2 remote failure: ", sprint(showerror, git_failure))

    spawn_failure = try
        run(`$(Base.julia_cmd()) --startup-file=no -e 'exit()'`)
        nothing
    catch error
        error
    end
    @assert spawn_failure isa Base.IOError && spawn_failure.code == Base.UV_ENOSYS
    println("child process failure: ", Base.uverrorname(spawn_failure.code))
end

check_packages()
