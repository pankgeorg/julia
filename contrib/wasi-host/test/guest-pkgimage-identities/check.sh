#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
exe=$(realpath "${1:?pass the prefix linked with main.c}")/bin/julia
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
export http_proxy=http://127.0.0.1:9
export https_proxy=$http_proxy all_proxy=$http_proxy HTTP_PROXY=$http_proxy HTTPS_PROXY=$http_proxy ALL_PROXY=$http_proxy
export no_proxy=127.0.0.1,localhost NO_PROXY=127.0.0.1,localhost
export JULIA_PKG_OFFLINE=true JULIA_PKG_SERVER=$http_proxy JULIA_PKG_USE_CLI_GIT=false
export NODE=${NODE:-node}
"$NODE" --version
sha256sum "$exe.wasm" | tee runtime
depot() {
    export JULIA_DEPOT_PATH=$work/$1 JULIA_LOAD_PATH=$work/$1/sources:@stdlib
}
depot producer
mkdir -p producer/sources
cp -R "$here"/../guest-jit-precompile/packages/{PCLeaf,PCMid} producer/sources/
for mod in PCNoise PCWitness; do
    printf 'module %s\nf(x::Int) = x + 1\ng(x::Int) = x + 2\nprecompile(f, (Int,))\nprecompile(g, (Int,))\nend\n' "$mod" > "producer/sources/$mod.jl"
done
(
    printf 'identity fixture v1\n--startup-file=no --pkgimages=no --compiled-modules=yes\n'
    cut -d' ' -f1 runtime
    cd producer/sources
    LC_ALL=C find . -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum
) | sha256sum | awk '{print "fixture graph " $1}'
"$exe" --startup-file=no --pkgimages=no --compiled-modules=yes -e 'using PCMid, PCNoise, PCWitness'
(cd producer && sha256sum compiled/*/*/*.ji compiled/*/*.ji | tee ../hashes)
run() {
    local mode=$1
    sha256sum -c runtime
    IDENTITY_MODE=$mode "$exe" --startup-file=no --pkgimages=existing --compiled-modules=existing \
        --compile=no "$here/probe.jl" "$mode" | tee "$mode.log"
    for package in PCLeaf PCMid PCWitness PCNoise; do
        [[ $(grep -c "^hook $package " "$mode.log") == 1 ]]
    done
    grep -qx 'before initializer count=0' "$mode.log"
    grep -qx 'rejected swapped ordinal' "$mode.log"
    grep -qx 'rejected invalidated caller' "$mode.log"
    grep -qx 'rejected stale method' "$mode.log"
    grep -qx 'initializer count=1 result=333833500 after_gc=14 latest=7' "$mode.log"
}
run save
[[ $(od -An -v -tx1 -N32 identity | tr -d ' \n') == "$(awk '/\/PCLeaf\// {print $1}' hashes)" ]]
printf 'identity='
od -An -v -tx1 identity | tr -d ' \n'
echo
mv producer moved
depot moved
run early
run late
[[ $(sed -n 's/^resolved .*ci=//p' early.log) != "$(sed -n 's/^resolved .*ci=//p' late.log)" ]]
(cd moved && sha256sum -c ../hashes)
IDENTITY_MODE=off "$exe" --startup-file=no --pkgimages=no --compiled-modules=existing \
    --compile=no -e 'using PCMid; @assert PCMid.INIT_COUNT[] == 1' > off.log
if grep -q '^hook ' off.log; then exit 1; fi
echo 'package identities passed'
