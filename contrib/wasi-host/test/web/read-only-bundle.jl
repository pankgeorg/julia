# This file is a part of Julia. License is MIT: https://julialang.org/license

function read_only(f)
    try
        f()
    catch err
        occursin("read-only file system", lowercase(sprint(showerror, err))) || rethrow()
        return
    end
    error("mutation succeeded on the read-only bundle")
end

project = "/opt/bundle/project/Project.toml"
package = "/opt/bundle/depot/package.jl"
source = "/opt/replacement"
stdlib = "/julia/share/julia/stdlib/v1.14/UUIDs/src/UUIDs.jl"
@assert read(project, String) == "bundled project"
@assert read(package, String) == "bundled package"
@assert filemode(project) & 0o222 == 0 "the bundled project has write bits"
@assert filemode(dirname(package)) & 0o222 == 0

@assert !isempty(read(stdlib, String))
read_only(() -> open(stdlib, "r+"))
read_only(() -> open(project, "r+"))
read_only(() -> write(package, "overwrite"))
read_only(() -> chmod(project, 0o644))
read_only(() -> touch(project))
read_only(() -> mkdir("/opt/bundle/depot/new"))
read_only(() -> hardlink(package, "/opt/link"))
read_only(() -> symlink(project, "/opt/bundle/link"))
read_only(() -> rm(package))
read_only(() -> Base.Filesystem.rename("/opt/bundle/depot", "/opt/moved"))
read_only(() -> Base.Filesystem.rename("/opt", "/moved"))
read_only(() -> Base.Filesystem.rename(source, project))
read_only(() -> Base.Filesystem.rename(package, source))
@assert read(source, String) == "replacement"

write(source, "still writable")
@assert read(source, String) == "still writable"
@assert read(project, String) == "bundled project"
@assert read(package, String) == "bundled package"
for path in ["/home/web/saved", "/tmp/work"]
    write(path, "writable")
    @assert read(path, String) == "writable"
end
println("READ-ONLY BUNDLE OK")
