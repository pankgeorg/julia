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
create() {
    depot "$1"
    mkdir -p "$1/sources"
    cp -R "$here/../guest-jit-precompile/packages/PCLeaf" "$1/sources/"
    "$exe" --startup-file=no --pkgimages=no --compiled-modules=yes -e 'using PCLeaf'
    local files=("$JULIA_DEPOT_PATH"/compiled/*/PCLeaf/*.ji)
    [[ ${#files[@]} == 1 && -f ${files[0]} ]]
    cache=${files[0]}
}

"$NODE" --version
sha256sum "$exe.wasm"
create original
"$exe" --startup-file=no --pkgimages=no --compiled-modules=existing --compile=no "$producer/modules.jl" > modules.txt
python3 "$producer/inputs.py" "$exe" "$build" "$cache" "$JULIA_DEPOT_PATH/sources/PCLeaf" > leaf.json
"$NODE" "$producer/records.mjs" "$cache" leaf
"${node[@]}" "$here/../../pkgimage-emit.mjs" "$exe" "$cache" leaf.runtime leaf.request "$cache.wasm"
cp leaf.runtime "$cache.wasm/runtime.bin"
cp leaf.request "$cache.wasm/request.bin"
pin=$(sha256sum "$cache.wasm/receipt.json" | cut -d' ' -f1)
echo "$pin" > pin
(cd original && sha256sum compiled/*/PCLeaf/*.ji > ../hashes)
mv original moved
depot moved
cache=$JULIA_DEPOT_PATH/${cache#*/original/}
side=$cache.wasm
"$NODE" "$here/admission.mjs" "$exe" "$pin:$cache"
consume() {
    local mode=$1
    shift
    WASM_HOST_OPTIONS="--pkgimage=$pin:$cache" "$exe" --startup-file=no "$@" "$here/probe.jl" "$mode" "$cache"
}
existing=(--compiled-modules=existing --pkgimages=existing)
consume tier "${existing[@]}"
consume off "${existing[@]}" --compile=no
for mode in tier off witness-tier witness-off shift-tier shift-off data force disabled; do
    "${node[@]}" "$here/host.mjs" "$exe" "$cache" "$pin" "$mode"
done
# A missing receipt makes even an unsuccessful open visible under --trace.
options() {
    local label=$1 expected=$2
    shift 2
    local log=options-$label.log
    WASM_HOST_OPTIONS="--trace --pkgimage=$pin:$PWD/missing.ji" "$exe" --startup-file=no --compile=no \
        --compiled-modules=existing "$@" 2>"$log"
    if [[ $expected == read ]]; then
        grep -q 'package image skipped: .*ENOENT.*receipt.json' "$log"
    elif grep -Eq 'package image skipped:|io op=47 ' "$log"; then
        echo "unexpected sidecar access for $label" >&2
        exit 1
    fi
    echo "options $label $expected"
}
probe=("$here/probe.jl" opt-out "$cache")
options missing read --pkgimages=existing "${probe[@]}"
options default skip "$here/probe.jl" default "$cache"
options no skip --pkgimages=no "${probe[@]}"
options last-no skip --pkgimages=existing --pkgimages no "${probe[@]}"
options bypass skip --pkgimages=existing --compiled-modules=no "$here/probe.jl" bypass "$cache"
options spaced-bypass skip --pkgimages=existing --compiled-modules no "$here/probe.jl" bypass "$cache"
options argument skip -- "${probe[@]}" --pkgimages=existing
options value skip --trace-compile --pkgimages=existing "${probe[@]}"
consume off --compile=no --pkgimages existing
consume off --compile=no --pkgimages=no --pkgimages=existing
consume off --compile=no --compiled-modules=no --compiled-modules existing --pkgimages=existing
consume off --compile=no --pkgimages=existing --trace-compile --pkgimages=no
WASM_HOST_OPTIONS="--pkgimage=$pin:$cache" "$exe" --startup-file=no --compile=no --pkgimages=existing \
    -- "$here/probe.jl" off "$cache" --pkgimages=no --compiled-modules=no
consume flags "${existing[@]}" --compile=no -O1
if "$exe" --pkgimages=yes -e 'using PCLeaf' > yes.log 2>&1; then exit 1; fi
grep -F -- '--pkgimages=yes is unsupported on WASI' yes.log

bad() {
    local mode=$1
    pin=$("$NODE" "$here/damage.mjs" "$mode" "$cache" "$pin" "$exe")
    consume "$mode" "${existing[@]}" --compile=no
}
(cd moved && sha256sum -c ../hashes)
cp -R "$side" clean
cp "$cache" clean.ji
for mode in receipt request companion runtime preferences corrupt-data; do
    (bad "$mode")
    cp -R clean/. "$side/"
    cp clean.ji "$cache"
done
(cd moved && sha256sum -c ../hashes)
first=$cache
create rebuilt
if cmp -s "$first" "$cache"; then exit 1; fi
sha256sum "$first" "$cache"
cp -R clean "$cache.wasm"
bad independent
"${node[@]}" "$here/host.mjs" "$exe" "$cache" "$pin" stale "$first"
echo 'package image loading passed'
