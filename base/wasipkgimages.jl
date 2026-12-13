# This file is a part of Julia. License is MIT: https://julialang.org/license

function wasm_image_io(req, reply=nothing)
    return ccall((:uv__wasi_io_sync, "libuv"), Cint,
                 (UInt32, Ptr{UInt8}, Csize_t, Ptr{UInt8}, Csize_t, Ptr{UInt64}),
                 48, req, length(req), reply === nothing ? C_NULL : reply,
                 reply === nothing ? 0 : length(reply), C_NULL)
end

function wasm_source_hash(hash, dir, budget, depth=0)
    depth <= 16 && !islink(dir) || error("unsupported package directory")
    entries = String[]
    for name in readdir(dir)
        (budget[1] -= 1) >= 0 || error("too many package files")
        path = joinpath(dir, name)
        islink(path) && error("unsupported package link")
        push!(entries, isdir(path) ? name * "/" : name)
    end
    tree = IOBuffer()
    for name in sort!(entries)
        path = joinpath(dir, name)
        if endswith(name, "/")
            digest = wasm_source_hash(hash, path, budget, depth + 1)
            write(tree, "40000 ", chop(name), UInt8(0), digest)
        else
            isfile(path) && filemode(path) & 0o111 == 0 || error("unsupported package file")
            (budget[2] -= filesize(path)) >= 0 || error("package too large")
            bytes = read(path)
            digest = hash([codeunits(string("blob ", length(bytes), '\0')); bytes])
            write(tree, "100644 ", name, UInt8(0), digest)
        end
    end
    bytes = take!(tree)
    return hash([codeunits(string("tree ", length(bytes), '\0')); bytes])
end

function wasm_image_node!(io, seen, entries, project, pkg, hash)
    pkg in seen && return
    length(seen) < 16 || error("package graph too large")
    push!(seen, pkg)
    haskey(loaded_modules, pkg) && error("already loaded")
    haskey(package_locks, pkg) && error("already loading")
    entry = only(entries[pkg.name])
    id = entry["uuid"]
    UUID(id) == pkg.uuid || error("different package")
    any(k -> haskey(entry, k), ("path", "entryfile", "repo-url", "repo-rev", "repo-subdir")) &&
        error("local or unregistered package")
    tree = entry["git-tree-sha1"]
    spec, env = locate_package_env(pkg, project)
    env == project && spec.julia_edition == (1, 13) || error("unsupported package resolution")
    dir = abspath(find_installed_tree(pkg, SHA1(tree)))
    spec.path == joinpath(dir, "src", pkg.name * ".jl") || error("nonstandard entry point")
    source = bytes2hex(wasm_source_hash(hash, dir, [512, 1 << 20]))
    declared = parsed_toml(joinpath(dir, "Project.toml"))
    for field in ("deps", "weakdeps")
        deps = get(declared, field, Dict())
        actual = get(entry, field, String[])
        if actual isa Dict
            actual == deps || error("different dependencies")
        else
            sort(actual) == sort!(collect(keys(deps))) || error("different dependencies")
        end
        for name in sort!(collect(keys(deps)))
            field == "weakdeps" && !haskey(entries, name) && continue
            wasm_image_node!(io, seen, entries, project, PkgId(UUID(deps[name]), name), hash)
        end
    end
    normalize(ext) = Dict(k => (v isa String ? [v] : v) for (k,v) in get(ext, "extensions", Dict()))
    normalize(declared) == normalize(entry) || error("different extensions")
    for value in (pkg.name, id, tree, entry["version"], source)
        occursin('\0', value) && error("invalid package field")
        write(io, value, UInt8(0))
    end
end

function wasm_image_snapshot(pkg, project)
    isempty(DEPOT_PATH) && return
    active_project() == project == first(load_path()) || return
    preresolved_table() === nothing || return
    any(lock -> lock[1] === current_task(), values(package_locks)) && return
    isempty(get_preferences()) || return
    p = parsed_toml(project)
    haskey(p, "sources") && return
    UUID(p["deps"][pkg.name]) == pkg.uuid || return
    manifest = project_file_manifest_path(project)
    entries = parsed_toml(manifest)["deps"]
    sha = loaded_modules[PkgId(UUID("ea8e919c-243c-51af-8825-aaa63cd721ce"), "SHA")]
    manager = get(loaded_modules, PkgId(UUID("44cfe95a-1eb2-52ea-b672-e2afdf69b78f"), "Pkg"), nothing)
    offline = get_bool_env("JULIA_PKG_OFFLINE", false) !== false ||
        (manager !== nothing && manager.OFFLINE_MODE[])
    io = IOBuffer()
    write(io, UInt8(1), UInt8(1), UInt8(offline))
    wasm_image_node!(io, Set{PkgId}(), entries, project, pkg, sha.sha256)
    return (take!(io), project, manifest, read(project), read(manifest), copy(DEPOT_PATH), copy(load_path()))
end

function wasm_image_fetch(pkg, project)
    assert_havelock(require_lock)
    opts = JLOptions()
    if opts.use_pkgimages != 2 || opts.use_compiled_modules == 0 || generating_output() ||
            opts.code_coverage != 0 || opts.malloc_log != 0 || _cacheflag_to_uint8(CacheFlags()) != 162 ||
            require_lock.reentrancy_cnt != 1 || SESSION_LOADING_CACHE[] !== nothing ||
            haskey(loaded_modules, pkg) || haskey(package_locks, pkg) || pkg.uuid === nothing
        return
    end
    try
        wasm_image_io(UInt8[1, 0]) == 2 || return
        before = invokelatest(wasm_image_snapshot, pkg, project)
        before === nothing && return
        handle = wasm_image_io(first(before))
        handle >= 2 || return
        fd = RawFD(handle - 2)
        try
            reply = Vector{UInt8}(undef, 4096)
            req = IOBuffer()
            write(req, UInt8(1), UInt8(2), htol(reinterpret(UInt32, fd)))
            collect_req = take!(req)
            for attempt in 1:2
                # A direct require may have borrowed a cache owned by another task. Re-resolve uncached.
                LOADING_CACHE[] = nothing
                unlock(require_lock)
                try
                    invokelatest(wait, fd; readable=true)
                finally
                    lock(require_lock)
                    LOADING_CACHE[] = nothing
                    empty!(TOML_CACHE.d)
                end
                before == invokelatest(wasm_image_snapshot, pkg, project) || return
                size = wasm_image_io(collect_req, reply) - 2
                size == 0 && continue
                0 < size <= length(reply) && return String(resize!(reply, size))
                return
            end
        finally
            ccall(:close, Cint, (Cint,), fd)
        end
    catch err
        err isa InterruptException && rethrow()
        @debug "Skipping optional package image" exception=(err, catch_backtrace())
    end
    return nothing
end

function wasm_require_image(pkg, env, depot)
    task_local_storage(:wasm_package_image, (pkg, depot)) do
        _require_prelocked(pkg, env)
    end
end

function warmup_pkgimage(pkg::PkgId)
    @lock require_lock begin
        loading_cache() === nothing || return false
        LOADING_CACHE[] = LoadingCache()
        try
            return wasm_image_fetch(pkg, active_project()) !== nothing
        finally
            LOADING_CACHE[] = nothing
        end
    end
end
