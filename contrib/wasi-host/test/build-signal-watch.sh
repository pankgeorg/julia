#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

set -euo pipefail
if [[ $# -lt 3 || $# -gt 4 || ( $1 != 32 && $1 != 64 ) ]]; then
    echo "usage: $0 32|64 RUNTIME_BUILD OUTPUT_DIR [watch|exit]" >&2
    exit 2
fi
: "${WASI_TOOLCHAIN_BINDIR:?}" "${WASI_SYSROOT:?}" "${NODE:?}"
width=$1
build=$(realpath "$2")
out=$(realpath -m "$3")
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../../.." && pwd)
case ${4:-watch} in
    watch) fixture=t19-signal-watch; command=signal-watch ;;
    exit) fixture=t20-signal-exit; command=signal-exit ;;
    *) exit 2 ;;
esac
mkdir -p "$out"
"$WASI_TOOLCHAIN_BINDIR/clang" --target="wasm$width-wasip1" --sysroot="$WASI_SYSROOT" \
    -mexception-handling -mtail-call -mllvm -wasm-enable-sjlj -mllvm -wasm-use-legacy-eh=false \
    -D_WASI_EMULATED_SIGNAL -D_WASI_EMULATED_GETPID -D_WASI_EMULATED_PROCESS_CLOCKS \
    -DJL_LIBRARY_EXPORTS_INTERNAL -DJL_NO_LLVM -DJL_DISABLE_LIBUNWIND -Wno-nullability-completeness \
    -I"$build/src" -I"$build/usr/include" -I"$tree/src" -I"$tree/src/support" -O2 \
    -c "$here/$fixture.c" -o "$out/$command.o"
make -j4 -C "$build/cli" SHELL=/bin/bash wasm-command \
    WASI_COMMAND_OBJECT="$out/$command.o" WASI_IMAGE_STAGE_DIR="$out" WASI_NODE="$NODE" \
    WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS= wasi_image_error=
mv "$out/julia.wasm" "$out/$command.wasm"
