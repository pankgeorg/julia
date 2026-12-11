# This file is a part of Julia. License is MIT: https://julialang.org/license

# The guest's side of the persistent mount checks (cases persist-*.json): the
# home directory is a persistent mount, and the page loads run on one
# browser profile.
#
#   persist.jl write          writes files of every shape below ~ and the
#                             depot, then prints "MANIFEST <line>" for every
#                             node below ~ (path, type, mode, inode, links,
#                             size, mtime, ctime, contents digest or target)
#   persist.jl verify FILE    a later session: compares the manifest with
#                             the lines of FILE (the first session's output)
#   persist.jl crash-write    writes numbered files, half of them by rename
#                             into place, logging each, and takes a pid lock
#                             it never releases; the page is killed meanwhile
#   persist.jl crash-verify   checks that what was stored is a prefix of
#                             that sequence, and that the pid lock is taken
#                             again within its stale age

using SHA, Printf
import FileWatching

const HOME = homedir()
const DEPOT = first(DEPOT_PATH)

function manifest(root = HOME)
    lines = String[]
    function visit(path)
        st = lstat(path)
        kind = islink(st) ? "link" : isdir(st) ? "dir" : isfile(st) ? "file" : "other"
        what = kind == "link" ? readlink(path) : kind == "file" ? bytes2hex(open(sha256, path)) : ""
        fields = join((repr(getfield(st, f)) for f in fieldnames(typeof(st)) if f !== :desc), ",")
        push!(lines, "$(relpath(path, root)) $kind $fields $what")
        if kind == "dir"
            for name in sort(readdir(path))
                visit(joinpath(path, name))
            end
        end
    end
    visit(root)
    return lines
end

pattern(n, seed) = UInt8[(i * 31 + seed * 7 + (i >> 9)) % 251 for i in 1:n]

function write_shapes()
    fd = Base.Filesystem.open("/limited/file", Base.Filesystem.JL_O_WRONLY | Base.Filesystem.JL_O_CREAT, 0o600)
    try
        write(fd, zeros(UInt8, 2048))
        error("write past quota succeeded")
    catch e
        @assert e isa Base.IOError && e.code == Base.UV_ENOSPC
        println("ENOSPC")
    finally
        close(fd)
    end
    notebooks = mkpath(joinpath(HOME, "notebooks"))
    write(joinpath(notebooks, "saved.jl"), "# A saved notebook\n")
    # mkdir -p of existing and new paths, twice, as concurrent Pkg tasks do.
    @sync for _ in 1:4
        @async mkpath(joinpath(DEPOT, "packages", "Example", "abcde", "src"))
    end
    mkpath(joinpath(DEPOT, "environments", "v1.14"))
    write(joinpath(DEPOT, "environments", "v1.14", "Project.toml"), "[deps]\n")
    # Atomic replacement: a temporary file renamed over an existing one, and
    # a directory renamed into place.
    write(joinpath(DEPOT, "environments", "v1.14", "Manifest.toml"), "old manifest\n")
    tmp = joinpath(DEPOT, "environments", "v1.14", ".Manifest.toml.tmp")
    write(tmp, "julia_version = \"1.14.0\"\nmanifest_format = \"2.0\"\n")
    Base.Filesystem.rename(tmp, joinpath(DEPOT, "environments", "v1.14", "Manifest.toml"))
    staging = mkpath(joinpath(DEPOT, "artifacts", "tmp-staging", "bin"))
    write(joinpath(staging, "tool"), pattern(5000, 1))
    chmod(joinpath(staging, "tool"), 0o755)
    symlink("bin/tool", joinpath(DEPOT, "artifacts", "tmp-staging", "tool"))
    mv(joinpath(DEPOT, "artifacts", "tmp-staging"), joinpath(DEPOT, "artifacts", "0123456789abcdef"))
    symlink(joinpath(DEPOT, "artifacts", "0123456789abcdef"), joinpath(DEPOT, "artifacts", "alias"))
    hardlink(joinpath(DEPOT, "environments", "v1.14", "Project.toml"), joinpath(DEPOT, "Project.hardlink"))
    chmod(joinpath(DEPOT, "Project.hardlink"), 0o600)
    # Truncation down and up, append mode, a sparse write, a large file in
    # 64 KiB writes.
    open(joinpath(HOME, "truncated"), "w") do io
        write(io, pattern(70000, 2))
        truncate(io, 100)
        truncate(io, 3000)
    end
    for i in 1:3
        open(io -> println(io, "line $i"), joinpath(HOME, "appended.log"), "a")
    end
    open(joinpath(HOME, "sparse"), "w") do io
        seek(io, 3 * 2^20 + 5)
        write(io, "end")
    end
    open(joinpath(HOME, "large"), "w") do io
        block = pattern(65536, 3)
        for i in 1:(200 * 16)
            block[1] = i % 256
            write(io, block)
        end
    end
    # Unlinked while open; a directory listed while it changes.
    io = open(joinpath(HOME, "gone"), "w+")
    write(io, "still readable")
    rm(joinpath(HOME, "gone"))
    seekstart(io)
    @assert read(io, String) == "still readable"
    close(io)
    churn = mkpath(joinpath(HOME, "churn"))
    for i in 1:20
        write(joinpath(churn, "f$i"), "$i")
    end
    for name in readdir(churn)
        parse(Int, name[2:end]) % 2 == 0 && rm(joinpath(churn, name))
    end
    write(joinpath(HOME, "executable.sh"), "#!/bin/sh\necho hi\n")
    chmod(joinpath(HOME, "executable.sh"), 0o755)
    touch(joinpath(HOME, "notebooks", "saved.jl"))
end

function verify(expected_file)
    expected = [l[length("MANIFEST ")+1:end] for l in eachline(expected_file) if startswith(l, "MANIFEST ")]
    got = manifest()
    bad = 0
    want = Dict(split(l, ' '; limit = 2)[1] => l for l in expected)
    have = Dict(split(l, ' '; limit = 2)[1] => l for l in got)
    for (path, line) in want
        if get(have, path, nothing) != line
            println("DIFF expected: ", line)
            println("DIFF got:      ", get(have, path, "(missing)"))
            bad += 1
        end
    end
    for path in keys(have)
        haskey(want, path) || (println("DIFF unexpected: ", have[path]); bad += 1)
    end
    @assert isexecutable(joinpath(DEPOT, "artifacts", "alias", "tool"))
    @assert read(joinpath(HOME, "sparse"))[1:3*2^20+5] == zeros(UInt8, 3 * 2^20 + 5)
    println("VERIFIED $(length(want)) nodes, $bad differences")
    println(bad == 0 ? "PERSIST OK" : "PERSIST FAILED")
end

const CRASH = joinpath(HOME, "crash")
crash_bytes(i) = fill(UInt8(i % 251), 1000 + 997 * (i % 50))

function crash_write()
    mkpath(CRASH)
    global held = FileWatching.mkpidlock(joinpath(HOME, "held.pid"); stale_age = 5)
    println("LOCKED pid=", getpid())
    i = 0
    while true
        i += 1
        name = joinpath(CRASH, "f$i")
        if iseven(i)
            write(name * ".tmp", crash_bytes(i))
            Base.Filesystem.rename(name * ".tmp", name)
        else
            write(name, crash_bytes(i))
        end
        open(io -> println(io, i), joinpath(CRASH, "log"), "a")
        i % 50 == 0 && (println("WROTE $i"); flush(stdout))
        i % 10 == 0 && sleep(0.001)
    end
end

function crash_verify()
    logged = parse.(Int, readlines(joinpath(CRASH, "log")))
    @assert isfile(joinpath(HOME, "held.pid"))
    n = length(logged)
    @assert n > 0
    @assert logged == 1:n "the log is not 1:$n"
    bad = 0
    published = Set("f$i" for i in 1:n)
    for i in 1:n
        read(joinpath(CRASH, "f$i")) == crash_bytes(i) || (bad += 1; println("BAD f$i before the log's end"))
    end
    # Only the next even file may have a staging name, before its rename.
    nxt = "f$(n + 1)"
    names = readdir(CRASH)
    for name in names
        name == "log" && continue
        if name == nxt || (iseven(n + 1) && name == nxt * ".tmp" && !(nxt in names))
            read(joinpath(CRASH, name)) == crash_bytes(n + 1) || (bad += 1; println("BAD partial $name"))
        elseif !(name in published)
            bad += 1
            println("BAD unexpected $name")
        end
    end
    println("PREFIX $n files logged, $bad inconsistencies")
    @assert bad == 0
    t = time()
    lock = FileWatching.mkpidlock(joinpath(HOME, "held.pid"); stale_age = 5)
    elapsed = time() - t
    @printf("RELOCKED after %.1f s, pid %d\n", elapsed, getpid())
    @assert elapsed < 9
    close(lock)
    println("PERSIST OK")
end

function main(args)
    if args[1] == "write"
        write_shapes()
        foreach(l -> println("MANIFEST ", l), manifest())
        println("WRITTEN")
    elseif args[1] == "verify"
        verify(args[2])
    elseif args[1] == "crash-write"
        crash_write()
    elseif args[1] == "crash-verify"
        crash_verify()
    end
end

main(ARGS)
