#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

set -euo pipefail
if [[ $# != 4 || ( $1 != 32 && $1 != 64 ) ]]; then
    echo "usage: $0 32|64 RUNTIME_BUILD STAGE OUTPUT" >&2
    exit 2
fi
: "${WASI_TOOLCHAIN_BINDIR:?}" "${WASI_SYSROOT:?}" "${NODE:?}"
width=$1
build=$(realpath "$2")
stage=$(realpath -m "$3")
dest=$(realpath -m "$4")
web=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$web/../../../.." && pwd)
triple="wasm$width-wasip1"
cc="$WASI_TOOLCHAIN_BINDIR/clang"
libuv="$build/usr/lib/libuv.a"
mkdir -p "$stage" "$dest"
flags=(--target="$triple" --sysroot="$WASI_SYSROOT" -mexception-handling -mtail-call
    -mllvm -wasm-enable-sjlj -mllvm -wasm-use-legacy-eh=false -fno-optimize-sibling-calls
    -D_WASI_EMULATED_SIGNAL -D_WASI_EMULATED_MMAN
    -D_WASI_EMULATED_PROCESS_CLOCKS -D_WASI_EMULATED_GETPID)
libs=(-lsetjmp -lwasi-emulated-signal -lwasi-emulated-process-clocks -lwasi-emulated-mman -lwasi-emulated-getpid)
if [[ -f "$WASI_SYSROOT/lib/$triple/libwasi-emulated-pthread.a" ]]; then
    libs+=(-lwasi-emulated-pthread)
fi
if [[ "$width" == 64 ]]; then
    port=("$build/deps"/libuv-*-wasi-src)
    host_module=$(sed -n 's/^#define JL_WASM_HOST_MODULE "\([A-Za-z0-9_]*\)".*/\1/p' "$tree/src/wasm-host.h")
    test_flags=(-O2 -I"$build/usr/include" -I"${port[0]}/src/unix" "-DUV_WASI_HOST_MODULE=\"$host_module\"")
    "$cc" "${flags[@]}" "${test_flags[@]}" "$web/file-mapping.c" "$build/src/wasi-mmap.static.o" \
        "$libuv" "${libs[@]}" -Wl,--export=__stack_pointer,--max-memory=67108864 \
        "-Wl,@$tree/contrib/wasi-link-flags.rsp" -o "$dest/file-mapping.wasm"
    "$cc" "${flags[@]}" "${test_flags[@]}" "$web/../fs-event-nowait.c" \
        "$libuv" "${libs[@]}" -Wl,--export=__stack_pointer -o "$dest/file-watch.wasm"
    "$cc" "${flags[@]}" "${test_flags[@]}" "$web/signals.c" \
        "$libuv" "${libs[@]}" -Wl,--export=__stack_pointer -o "$dest/signals.wasm"
fi
"$cc" "${flags[@]}" -O2 -Wno-nullability-completeness -DJL_LIBRARY_EXPORTS_INTERNAL \
    -DJL_NO_LLVM -DJL_DISABLE_LIBUNWIND -I"$build/src" -I"$build/usr/include" -I"$tree/src" -I"$tree/src/support" \
    -c "$web/../gc-ceiling/probe.c" -o "$stage/probe.o"
make -j4 -C "$build/cli" SHELL=/bin/bash wasm-command \
    WASI_COMMAND_OBJECT="$stage/probe.o" WASI_IMAGE_STAGE_DIR="$stage" WASI_NODE="$NODE" \
    WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS= wasi_image_error=
cp "$stage/julia.wasm" "$dest/gc-ceiling.wasm"
bash "$web/../build-signal-watch.sh" "$width" "$build" "$stage/signal-watch"
cp "$stage/signal-watch/signal-watch.wasm" "$dest/signal-watch.wasm"
