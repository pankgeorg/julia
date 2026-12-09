#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

set -euo pipefail
: "${WASI_TOOLCHAIN_BINDIR:?}" "${WASI_SYSROOT:?}" "${NODE:?}"
width=$1
build=$(realpath "$2")
out=$(realpath -m "$3")
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../../.." && pwd)
mkdir -p "$out"
"$WASI_TOOLCHAIN_BINDIR/clang" --target="wasm$width-wasip1" --sysroot="$WASI_SYSROOT" \
    -mexception-handling -mtail-call -mllvm -wasm-enable-sjlj -mllvm -wasm-use-legacy-eh=false \
    -D_WASI_EMULATED_SIGNAL -D_WASI_EMULATED_GETPID -D_WASI_EMULATED_PROCESS_CLOCKS \
    -DJL_LIBRARY_EXPORTS_INTERNAL -DJL_NO_LLVM -DJL_DISABLE_LIBUNWIND -Wno-nullability-completeness \
    -I"$build/src" -I"$build/usr/include" -I"$tree/src" -I"$tree/src/support" -O2 \
    -c "$here/gmp-faults.c" -o "$out/gmp-faults.o"
make -j4 -C "$build/cli" SHELL=/bin/bash wasm-command \
    WASI_COMMAND_OBJECT="$out/gmp-faults.o" WASI_IMAGE_STAGE_DIR="$out" WASI_NODE="$NODE" \
    WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS= wasi_image_error=

run_fault() {
    (cd "$tree/base" && timeout --foreground 30 "$NODE" "$here/../run.mjs" "$out/julia.wasm" "$1")
}
for fault in div rem powm invert-failure sqrt root overflow exception set-nan set-inf mpf-init-nan cmp-nan alloc-overflow; do
    run_fault "$fault"
    echo "ok $fault"
done
for fault in mpfr-assert mpfr-precision; do
    status=0
    output=$(run_fault "$fault" 2>&1) || status=$?
    printf '%s\n' "$output"
    [[ $status == 1 && $output == *"before $fault"* && $output == *"unreachable"* ]]
    case $fault in
        mpfr-assert) [[ $output == *"MPFR assertion failed"* ]] ;;
        mpfr-precision) [[ $output == *"Maximal precision overflow"* ]] ;;
    esac
    echo "ok $fault"
done
