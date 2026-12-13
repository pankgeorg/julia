#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
producer=$here/../guest-pkgimage-emit
jit=$(realpath "${1:?compiler-enabled prefix}")
build=$(realpath "${2:?matching WASI build directory}")
lean=$(realpath "${3:?lean prefix}")
mkdir "${4:?fresh output directory}"
cd "$4"
: "${NODE:?set NODE to Node 24}" "${BROWSER:?set BROWSER to Chromium}"
export http_proxy=http://127.0.0.1:9
export https_proxy=$http_proxy all_proxy=$http_proxy HTTP_PROXY=$http_proxy HTTPS_PROXY=$http_proxy ALL_PROXY=$http_proxy
export no_proxy=127.0.0.1,localhost NO_PROXY=127.0.0.1,localhost JULIA_PKG_OFFLINE=true JULIA_PKG_SERVER=$http_proxy
unset JULIA_WASM_COMPILE_ALL JULIA_WASM_TIER_THRESHOLD JULIA_WASM_TIER_LOOPS
ulimit -S -s 24576
node=("$NODE" --stack-size=20480 --wasm-stack-switching-stack-size=20480)
exe=$jit/bin/julia
export JULIA_DEPOT_PATH=$PWD/depot JULIA_LOAD_PATH=$PWD/project:@stdlib
mkdir project sources public public/blobs
echo '[deps]' > project/Project.toml
echo 'manifest_format = "2.0"' > project/Manifest.toml
for name in PCLeaf WorldDep WorldPkg; do
    packet=guest-pkgimage-worlds
    if [[ $name == PCLeaf ]]; then packet=guest-jit-precompile; fi
    package=contrib/wasi-host/test/$packet/packages/$name
    tree=$(git -C "$here" rev-parse "HEAD:$package")
    src=$here/../$packet/packages/$name
    uuid=$(sed -n 's/^uuid = "\(.*\)"/\1/p' "$src/Project.toml")
    echo "$name = \"$uuid\"" >> project/Project.toml
    printf '\n[[deps.%s]]\ngit-tree-sha1 = "%s"\nuuid = "%s"\nversion = "0.1.0"\n' "$name" "$tree" "$uuid" >> project/Manifest.toml
    slug=$("$exe" --startup-file=no --compile=no -e 'print(Base.version_slug(Base.UUID(ARGS[1]), Base.SHA1(ARGS[2])))' "$uuid" "$tree")
    mkdir -p "depot/packages/$name"
    cp -R "$src" "depot/packages/$name/$slug"
    ln -s "../depot/packages/$name/$slug" "sources/$name"
done
cat >> project/Manifest.toml <<'EOF_PROJECT'
deps = ["WorldDep"]
[deps.WorldPkg.weakdeps]
PCWeak = "fc32336f-ac00-4572-b41f-11f295e8c362"
[deps.WorldPkg.extensions]
WorldExt = "PCWeak"
EOF_PROJECT
"$exe" --startup-file=no --pkgimages=no --compiled-modules=yes -e 'using PCLeaf, WorldPkg'
"$exe" --startup-file=no --pkgimages=no --compiled-modules=existing --compile=no "$producer/modules.jl" > modules.txt
for name in PCLeaf WorldDep WorldPkg; do
    cache=(depot/compiled/*/"$name"/*.ji)
    [[ ${#cache[@]} == 1 && -f $cache ]]
    python3 "$producer/inputs.py" "$exe" "$build" "$cache" "sources/$name" > "$name.json"
done
mkdir -p lean/packages
cp -R depot/packages/PCLeaf lean/packages/
JULIA_DEPOT_PATH=$PWD/lean "$lean/bin/julia" --startup-file=no --pkgimages=no --compiled-modules=yes -e 'using PCLeaf'
"${node[@]}" "$here/stage.mjs" "$exe"
for name in PCLeaf WorldPkg; do
    "${node[@]}" "$here/node.mjs" "$exe" "$name"
done
tar --dereference --format=gnu --owner=0 --group=0 -cf public/stdlib.tar -C "$jit" share/julia/stdlib
"$here/browser.sh" "$jit" "$lean"
