#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
exe=$(realpath "${1:?pass the prefix linked with main.c}")/bin/julia
layout=$(realpath "${2:?pass runtime-layout.txt}")
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
export http_proxy=http://127.0.0.1:9
export https_proxy=$http_proxy all_proxy=$http_proxy HTTP_PROXY=$http_proxy HTTPS_PROXY=$http_proxy ALL_PROXY=$http_proxy
export no_proxy=127.0.0.1,localhost NO_PROXY=127.0.0.1,localhost
export JULIA_PKG_OFFLINE=true JULIA_PKG_SERVER=$http_proxy JULIA_PKG_USE_CLI_GIT=false
export JULIA_DEPOT_PATH=$work/depot JULIA_LOAD_PATH=$work/sources:@stdlib
export NODE=${NODE:-node}
mkdir -p sources/PIProbe/src
cat > sources/PIProbe/Project.toml <<'PROJECT'
name = "PIProbe"
uuid = "9a51f929-8a5e-43fc-9eca-4b009980d77d"
version = "1.0.0"
PROJECT
cat > sources/PIProbe/src/PIProbe.jl <<'PROBE'
module PIProbe
const n = Ref(0)
__init__() = (n[] += 1)
@noinline f(x::Int) = x + 1
@noinline g(x::Int) = x + 2
precompile(f, (Int,))
precompile(g, (Int,))
end
PROBE
"$NODE" --version
sha256sum "$exe.wasm" | tee runtime
"$exe" --startup-file=no --pkgimages=no --compiled-modules=yes -e 'using PIProbe'
PI_MODE=save "$exe" --startup-file=no --pkgimages=existing --compiled-modules=strict \
    --compile=no "$here/probe.jl" save | tee keys
sha256sum -c runtime
ulimit -S -s 24576
set -- depot/compiled/*/PIProbe/*.ji
[[ $# == 1 ]]
"$NODE" "$here/vectors.mjs" "$exe" "$layout" "$1"
for mode in ${PI_MODES:-load shift rollback compete redefine exhaust}; do
    "$NODE" --stack-size=20480 --wasm-stack-switching-stack-size=20480 "$here/host.mjs" "$exe" "$mode" "$1"
done
