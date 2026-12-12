#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
build=$(realpath "${1:?pass the compiler-enabled build directory}")
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
make -s -j4 -C "$build/cli" wasm-fixture-jit-control WASI_FIXTURE_DIR="$out" \
    fixture_control="$here" fixture_control_outputs="$out/control/control.o"
"${NODE:-node}" "$here/../../run.mjs" --dir="$out" "$out/jit-control-fixed.wasm"
