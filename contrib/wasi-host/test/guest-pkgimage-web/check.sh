#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
host=$here/../..
producer=$here/../guest-pkgimage-emit
exe=$(realpath "${1:?pass the compiler-enabled prefix}")/bin/julia
build=$(realpath "${2:?pass the matching WASI build directory}")
mkdir "${3:?pass a fresh output directory}"
cd "$3"
: "${NODE:?set NODE to Node 24}" "${PLAYWRIGHT:?set PLAYWRIGHT to playwright-core/index.mjs}" "${BROWSER:?set BROWSER to Chromium}"
export http_proxy=http://127.0.0.1:9
export https_proxy=$http_proxy all_proxy=$http_proxy HTTP_PROXY=$http_proxy HTTPS_PROXY=$http_proxy ALL_PROXY=$http_proxy
export no_proxy=127.0.0.1,localhost NO_PROXY=127.0.0.1,localhost JULIA_PKG_OFFLINE=true JULIA_PKG_SERVER=$http_proxy
unset JULIA_WASM_COMPILE_ALL JULIA_WASM_TIER_THRESHOLD JULIA_WASM_TIER_LOOPS
ulimit -S -s 24576
node=("$NODE" --stack-size=20480 --wasm-stack-switching-stack-size=20480)
uuid=c35602ea-71de-4f12-9978-bb6b11c3406e
leaf=contrib/wasi-host/test/guest-jit-precompile/packages/PCLeaf
tree=$(git -C "$here" rev-parse "HEAD:$leaf")
export JULIA_DEPOT_PATH=$PWD/depot JULIA_LOAD_PATH=$PWD/project:@stdlib
mkdir project
printf '[deps]\nPCLeaf = "%s"\n' "$uuid" > project/Project.toml
printf 'manifest_format = "2.0"\n\n[[deps.PCLeaf]]\ngit-tree-sha1 = "%s"\nuuid = "%s"\nversion = "0.1.0"\n' "$tree" "$uuid" > project/Manifest.toml
slug=$("$exe" --startup-file=no --compile=no -e 'print(Base.version_slug(Base.UUID(ARGS[1]), Base.SHA1(ARGS[2])))' "$uuid" "$tree")
mkdir -p "$JULIA_DEPOT_PATH/packages/PCLeaf"
package="$JULIA_DEPOT_PATH/packages/PCLeaf/$slug"
cp -R "$here/../guest-jit-precompile/packages/PCLeaf" "$package"
"$exe" --startup-file=no --pkgimages=no --compiled-modules=yes -e 'using PCLeaf'
cache=("$JULIA_DEPOT_PATH"/compiled/*/PCLeaf/*.ji)
[[ ${#cache[@]} == 1 && -f $cache ]]
"$exe" --startup-file=no --pkgimages=no --compiled-modules=existing --compile=no "$producer/modules.jl" > modules.txt
# The N5 helper names the entry source after the input directory basename.
mkdir -p records
ln -s "$package" records/PCLeaf
python3 "$producer/inputs.py" "$exe" "$build" "$cache" "$PWD/records/PCLeaf" > leaf.json
"$NODE" "$producer/records.mjs" "$cache" leaf
"${node[@]}" "$host/pkgimage-emit.mjs" "$exe" "$cache" leaf.runtime leaf.request "$cache.wasm"
cp leaf.runtime "$cache.wasm/runtime.bin"
cp leaf.request "$cache.wasm/request.bin"
pin=$(sha256sum "$cache.wasm/receipt.json" | cut -d' ' -f1)
WASM_HOST_OPTIONS="--pkgimage=$pin:$cache" "$exe" --startup-file=no --compile=no --pkgimages=existing \
    --compiled-modules=existing "$here/../guest-pkgimage-node/probe.jl" off "$cache"
"$NODE" "$here/stage.mjs" "$exe.wasm" "$cache" "$package" "${cache#"$JULIA_DEPOT_PATH/"}" "$tree"
tar --dereference --format=gnu --owner=0 --group=0 -cf stdlib.tar -C "${exe%/bin/julia}" share/julia/stdlib
"$NODE" "$here/check.mjs" "$exe.wasm"
