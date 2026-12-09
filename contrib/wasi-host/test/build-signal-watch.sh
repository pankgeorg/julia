#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

set -euo pipefail
if [[ $# -lt 3 || $# -gt 4 || ( $1 != 32 && $1 != 64 ) ]]; then
    echo "usage: $0 32|64 RUNTIME_BUILD OUTPUT_DIR [watch|exit]" >&2
    exit 2
fi
: "${NODE:?}"
case ${4:-watch} in
    watch|exit) command=signal-${4:-watch} ;;
    *) exit 2 ;;
esac
make -j4 -C "$2/cli" "wasm-fixture-$command" WASI_FIXTURE_ARCH="wasm$1" \
    WASI_FIXTURE_DIR="$(realpath -m "$3")" WASI_NODE="$NODE"
