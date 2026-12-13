#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
producer=$here/../guest-pkgimage-emit
exe=$(realpath "${1:?pass the compiler-enabled prefix}")/bin/julia
build=$(realpath "${2:?pass the matching WASI build directory}")
mkdir "${3:?pass a fresh output directory}"
cd "$3"
export http_proxy=http://127.0.0.1:9
export https_proxy=$http_proxy all_proxy=$http_proxy HTTP_PROXY=$http_proxy HTTPS_PROXY=$http_proxy ALL_PROXY=$http_proxy
export no_proxy=127.0.0.1,localhost NO_PROXY=127.0.0.1,localhost
export JULIA_PKG_OFFLINE=true JULIA_PKG_SERVER=$http_proxy NODE=${NODE:-node}
unset JULIA_WASM_COMPILE_ALL JULIA_WASM_TIER_THRESHOLD JULIA_WASM_TIER_LOOPS
ulimit -S -s 24576
node=("$NODE" --stack-size=20480 --wasm-stack-switching-stack-size=20480)
depot() {
    export JULIA_DEPOT_PATH=$PWD/$1 JULIA_LOAD_PATH=$PWD/$1/sources:@stdlib
}
depot original
mkdir -p original/sources
cp -R "$here/packages/"* "$here/../guest-jit-precompile/packages/PCWeak" original/sources/
"$exe" --startup-file=no --pkgimages=no --compiled-modules=yes -e 'using WorldPkg, PCWeak'
"$exe" --startup-file=no --compile=no --pkgimages=no --compiled-modules=existing "$producer/modules.jl" > modules.txt
for name in WorldDep WorldPkg PCWeak; do
    files=(original/compiled/*/"$name"/*.ji)
    [[ ${#files[@]} == 1 && -f ${files[0]} ]]
    python3 "$producer/inputs.py" "$exe" "$build" "${files[0]}" "original/sources/$name" > "$name.json"
done
"${node[@]}" "$here/build.mjs" "$exe"
(cd original && sha256sum compiled/*/*/*.ji > ../hashes)
mv original moved
depot moved
for mode in off shift stale badroot jit; do
    "${node[@]}" "$here/host.mjs" "$exe" "$mode"
done
(cd moved && sha256sum -c ../hashes)
