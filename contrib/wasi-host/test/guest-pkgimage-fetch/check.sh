#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
builder=$here/../../pkgimage-builder
prefix=$(realpath "${1:?compiler-enabled prefix}")
build=$(realpath "${2:?matching build}")
out=$(realpath -m "${3:?fresh directory}")
: "${NODE:?set NODE to Node 24}" "${BROWSER:?set BROWSER to Chromium}"
export http_proxy=http://127.0.0.1:9
export https_proxy=$http_proxy all_proxy=$http_proxy HTTP_PROXY=$http_proxy HTTPS_PROXY=$http_proxy ALL_PROXY=$http_proxy
export no_proxy=127.0.0.1,localhost NO_PROXY=127.0.0.1,localhost JULIA_PKG_OFFLINE=true JULIA_PKG_SERVER=$http_proxy
ulimit -S -s 24576
mkdir -m 700 "$out"
"$NODE" "$builder/prepare.mjs" "$prefix" "$build" "$out"
"$NODE" "$builder/cli.mjs" catalog "$prefix" "$out/release.json" "$out/workers" > "$out/catalog.json"
tar --dereference --format=gnu --owner=0 --group=0 -cf "$out/stdlib.tar" -C "$prefix" share/julia/stdlib
"$NODE" "$here/check.mjs" "$prefix" "$out" "${4:-}"
