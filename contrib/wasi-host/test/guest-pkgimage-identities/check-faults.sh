#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
# Link faults.c with WASI_FIXTURE_WRAP="jl_wasm_pkg_snapshot ios_static_buffer ios_close jl_wasm_pkg_capture ijl_gc_set_cb_root_scanner ijl_alloc_svec"

set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
exe=$(realpath "${1:?pass the prefix linked with faults.c}")/bin/julia
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
export http_proxy=http://127.0.0.1:9
export https_proxy=$http_proxy all_proxy=$http_proxy HTTP_PROXY=$http_proxy HTTPS_PROXY=$http_proxy ALL_PROXY=$http_proxy
export no_proxy=127.0.0.1,localhost NO_PROXY=127.0.0.1,localhost
export JULIA_PKG_OFFLINE=true JULIA_PKG_SERVER=$http_proxy
export JULIA_DEPOT_PATH=$work/depot JULIA_LOAD_PATH=$work/sources:@stdlib
mkdir sources
cp -R "$here"/../guest-jit-precompile/packages/{PCLeaf,PCMid} sources/
sha256sum "$exe.wasm" | tee runtime
"$exe" --startup-file=no --pkgimages=no --compiled-modules=yes -e 'using PCMid'
run() {
    sha256sum -c runtime
    IDENTITY_FAULT=$1 "$exe" --startup-file=no --pkgimages=existing --compiled-modules=strict \
        --compile=no -e "$2" | tee "$1.log"
}
for fault in scanner svec; do
    run "$fault" '
        using PCMid, PCLeaf
        GC.gc(true)
        for (m, f) in ((PCLeaf, PCLeaf.sumsq), (PCMid, PCMid.total))
            @assert endswith(Base.pkgorigins[Base.PkgId(m)].cachepath, ".ji")
            ci = Base.specialize_method(Base._which(Tuple{typeof(f),Int})).cache
            @assert ci.inferred isa String && ci.owner === nothing
            @assert ci.min_world <= Base.get_world_counter() <= ci.max_world
        end
        caller = Base.specialize_method(Base._which(Tuple{typeof(PCMid.total),Int})).cache
        @assert PCMid.total(3) == 20
        @eval PCLeaf sumsq(n::Int) = n + 4
        @assert caller.max_world < Base.get_world_counter()
        @assert Base.invokelatest(PCMid.total, 3) == 13
        @assert PCMid.INIT_COUNT[] == 1
        println("verified caches and initializer count=1")'
    [[ $(grep -cx "inject $fault" "$fault.log") == 2 ]]
    grep -qx 'verified caches and initializer count=1' "$fault.log"
done
for fault in restore interrupt; do
    run "$fault" '
        try
            Base.require(Main, :PCLeaf)
            error("missing exception")
        catch err
            @assert err isa (ENV["IDENTITY_FAULT"] == "restore" ? OutOfMemoryError : InterruptException)
            println("caught ", typeof(err))
        end'
done
grep -qx 'throw during buffered restore' restore.log
grep -qx 'closed owning stream' restore.log
grep -qx 'caught OutOfMemoryError' restore.log
grep -qx 'inject interrupt' interrupt.log
grep -qx 'caught InterruptException' interrupt.log
echo 'package restore faults passed'
