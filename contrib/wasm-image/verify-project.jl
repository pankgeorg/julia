# This file is a part of Julia. License is MIT: https://julialang.org/license

for (name, uuid) in Base.parsed_toml(Base.active_project())["deps"]
    id = Base.PkgId(Base.UUID(uuid), name)
    Base.in_sysimage(id) || error("package missing from image: ", name)
end

manifest = joinpath(dirname(Base.active_project()), "Manifest.toml")
for (name, entries) in Base.parsed_toml(manifest)["deps"], entry in entries
    uuid = Base.UUID(entry["uuid"])
    mod = Base.maybe_root_module(Base.PkgId(uuid, name))
    isnothing(mod) && continue
    if haskey(entry, "version")
        pkgversion(mod) == VersionNumber(entry["version"]) || error("unexpected version of ", name)
    end
    root = if haskey(entry, "git-tree-sha1")
        slug = Base.version_slug(uuid, Base.SHA1(entry["git-tree-sha1"]))
        joinpath("/depot/packages", name, slug)
    else
        joinpath(Sys.STDLIB, name)
    end
    pkgdir(mod) == root || error("unexpected source of ", name, ": ", pathof(mod))
end
llvm = ccall(:jl_get_LLVM_VERSION, UInt32, ())
(llvm != 0) == (only(ARGS) == "yes") || error("unexpected compiler setting")
println("Verified resident project dependencies, LLVM=", llvm)
