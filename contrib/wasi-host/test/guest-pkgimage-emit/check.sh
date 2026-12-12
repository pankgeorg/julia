#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
exe=$(realpath "${1:?pass the compiler-enabled prefix}")/bin/julia
build=$(realpath "${2:?pass the matching WASI build directory}")
mkdir "${3:?pass a fresh output directory}"
cd "$3"
export http_proxy=http://127.0.0.1:9
export https_proxy=$http_proxy all_proxy=$http_proxy HTTP_PROXY=$http_proxy HTTPS_PROXY=$http_proxy ALL_PROXY=$http_proxy
export no_proxy=127.0.0.1,localhost NO_PROXY=127.0.0.1,localhost
export JULIA_PKG_OFFLINE=true JULIA_PKG_SERVER=$http_proxy
export NODE=${NODE:-node}
ulimit -S -s 24576
node_args=(--stack-size=20480 --wasm-stack-switching-stack-size=20480)
emit=("$NODE" "${node_args[@]}" "$here/../../pkgimage-emit.mjs")
check=("$NODE" "${node_args[@]}" "$here/check.mjs")
depot() {
    export JULIA_DEPOT_PATH=$PWD/$1 JULIA_LOAD_PATH=$PWD/$1/sources:@stdlib
}
prepare() {
    local package=$1 prefix=$2
    local caches=("$JULIA_DEPOT_PATH"/compiled/*/"$package"/*.ji)
    [[ ${#caches[@]} == 1 && -f ${caches[0]} ]]
    cache=${caches[0]}
    python3 "$here/inputs.py" "$exe" "$build" "$cache" "$JULIA_DEPOT_PATH/sources/$package" > "$prefix.json"
    "$NODE" "$here/records.mjs" "$cache" "$prefix"
}
create_leaf() {
    local path=$1
    shift
    depot "$path"
    mkdir -p "$path/sources"
    cp -R "$here/../guest-jit-precompile/packages/PCLeaf" "$path/sources/"
    "$exe" --startup-file=no --pkgimages=no --compiled-modules=yes "$@" -e 'using PCLeaf'
}
create_leaf original
"$exe" --startup-file=no --compile=no --pkgimages=no --compiled-modules=existing "$here/modules.jl" > modules.txt
prepare PCLeaf leaf
(cd original && sha256sum compiled/*/PCLeaf/*.ji > ../hashes)
"${emit[@]}" "$exe" "$cache" leaf.runtime leaf.request first
mv original moved
depot moved
cache=$JULIA_DEPOT_PATH/${cache#*/original/}
"${check[@]}" noise "$exe" "$cache" leaf
"${check[@]}" profile "$exe" "$cache" leaf
"${check[@]}" symbol "$exe" "$cache" leaf
JULIA_WASM_COMPILE_ALL=PCLeaf "$exe" --startup-file=no --pkgimages=no --compiled-modules=existing --compile=yes \
    -e 'include(ARGS[1]); using PCLeaf
        @assert PCLeaf.sumsq(1000) == 333833500
        @assert JITStats.how(PCLeaf.sumsq, (Int,)) === :compiled
        GC.gc(true)
        @assert PCLeaf.sumsq(3) == 14
        println("online requests=", JITStats.stats().requests)' "$here/../guest-jit-repl/jitstats.jl"
(cd moved && sha256sum -c ../hashes)
first_cache=$cache
create_leaf rebuilt
prepare PCLeaf other
cmp leaf.runtime other.runtime
cmp leaf.request other.request
"${emit[@]}" "$exe" "$cache" other.runtime other.request second
cp "$cache" second.ji
"${check[@]}" verify "$exe" "$first_cache" leaf

create_leaf covered --code-coverage=user
prepare PCLeaf coverage
"${check[@]}" coverage "$exe" "$cache" coverage

depot negative
dir=negative/sources/PCReject
mkdir -p "$dir/src"
cp "$here/PCReject.jl" "$dir/src/"
printf 'name = "PCReject"\nuuid = "b48bfa38-073d-4c44-8107-613500fadca2"\nversion = "0.1.0"\n' > "$dir/Project.toml"
"$exe" --startup-file=no --pkgimages=no --compiled-modules=yes -e 'using PCReject'
prepare PCReject negative-input
"${check[@]}" unsupported "$exe" "$cache" negative-input
echo 'package emission passed'
