#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=$here/../../../../src
bits=${1:?pass 32 or 64}
target=wasm$bits-wasip1
sysroot=${WASI_SYSROOT:?set WASI_SYSROOT}
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
"${CC:-clang}" --target="$target" --sysroot="$sysroot" -resource-dir "$sysroot/lib/clang-resource" \
    -O2 -Wall -I"$src" -mexec-model=reactor -Wl,--export-table,--growable-table \
    "$here/control.c" "$src/wasm-pkgimage-reader.c" "$src/wasm-code-install.c" -o "$out/test.wasm"
"${NODE:-node}" "$here/control.mjs" "$out/test.wasm" "$bits"
