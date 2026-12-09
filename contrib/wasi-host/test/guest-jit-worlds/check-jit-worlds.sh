#!/usr/bin/env bash
# Code compiled at run time under Julia's dispatch: links the compiler profile with the
# worlds fixture and runs it, at one width, in each engine tier where the frames matter.
set -euo pipefail

if [[ $# -lt 1 || ( $1 != 64 && $1 != 32 ) ]]; then
    echo "usage: $0 32|64 [mode...]" >&2
    exit 2
fi
width=$1
shift
modes=("$@")
if [[ ${#modes[@]} == 0 ]]; then modes=(worlds stack oom locals compile-all timings); fi
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../../../.." && pwd)
: "${WASI_SDK:?Set WASI_SDK to the directory containing Clang and wasm-ld}"
: "${WASI_SYSROOT:?Set WASI_SYSROOT to the WASI sysroot}"
: "${WASI_LLVM:?Set WASI_LLVM to the width-matched WASI LLVM installation prefix}"
: "${WASI_JULIA_INPUTS:?Set WASI_JULIA_INPUTS to the width-matched Julia IR build directory}"
: "${WASI_JIT_OUTPUT:?Set WASI_JIT_OUTPUT to the output directory}"
: "${WASI_JULIA_IMAGE:?Set WASI_JULIA_IMAGE to the seed image object}"
: "${WASI_JULIA_DESCRIPTOR:?Set WASI_JULIA_DESCRIPTOR to the descriptor object prefix}"
node=${WASI_NODE:-node}
sdk=$WASI_SDK
llvm=$WASI_LLVM
inputs=$WASI_JULIA_INPUTS
out=$WASI_JIT_OUTPUT
obj=$out/worlds-obj-$width
mkdir -p "$obj"
target=(--target=wasm"$width"-wasip1 --sysroot="$WASI_SYSROOT" -mexception-handling -mtail-call
    -mllvm -wasm-enable-sjlj -mllvm -wasm-use-legacy-eh=false -fno-optimize-sibling-calls)
headers=(-I"$tree/src" -I"$tree/src/support" -I"$tree/src/flisp" -I"$tree/deps/valgrind"
    -I"$llvm/include" -I"$inputs/usr/include" -I"$inputs/src")
defines=(-D_GNU_SOURCE -D_WASI_EMULATED_SIGNAL -D_WASI_EMULATED_MMAN -D_WASI_EMULATED_PROCESS_CLOCKS
    -D_WASI_EMULATED_GETPID -DJULIA_NUM_THREADS=1 -DJL_DISABLE_LIBUNWIND -DJL_LIBRARY_STATIC)
common=("${target[@]}" "${headers[@]}" "${defines[@]}" -O2 -Wno-nullability-completeness)
cpp=("${common[@]}" -std=c++17 -fno-exceptions -fno-rtti -DNDEBUG -DJL_NO_JIT
    -DJL_LIBRARY_EXPORTS_CODEGEN -Wno-return-type-c-linkage)
c=("${common[@]}" -DJL_LIBRARY_EXPORTS_INTERNAL)
maxmem=4294967296
if [[ $width == 64 ]]; then maxmem=17179869184; fi
link=(-Wl,-z,stack-size=8388608 "-Wl,--max-memory=$maxmem" -Wl,--export=__stack_pointer
    -Wl,--error-limit=0 -lsetjmp -lwasi-emulated-signal -lwasi-emulated-process-clocks
    -lwasi-emulated-mman -lwasi-emulated-getpid -ldl)
if [[ -f $WASI_SYSROOT/lib/wasm$width-wasip1/libwasi-emulated-pthread.a ]]; then
    link+=(-lwasi-emulated-pthread)
fi

passes=(pipeline llvm-simdloop llvm-ptls llvm-propagate-addrspaces llvm-alloc-opt llvm-alloc-helpers
    llvm-remove-addrspaces llvm-remove-ni llvm-julia-licm llvm-demote-float16 llvm-cpufeatures
    llvm-expand-atomic-modify llvm-gc-invariant-verifier llvm-final-gc-lowering llvm-final-gc-lowering-stock
    llvm-late-gc-lowering wasm-loop-poll wasm-frames wasm-jit wasm-jit-link)
printf '%s\0' "${passes[@]}" |
    xargs -0 -P4 -I @ "$sdk/clang++" "${cpp[@]}" -c "$tree/src/@.cpp" -o "$obj/@.o"
"$sdk/clang++" "${cpp[@]}" -c "$here/worlds.cpp" -o "$obj/worlds.o"
"$sdk/clang" "${c[@]}" -c "$here/main.c" -o "$obj/main.o"

link+=("-Wl,@$tree/contrib/wasi-link-flags.rsp")
deps=(uv utf8proc gmp mpfr pcre2-8 dSFMT z zstd target_parsing)
libs=(-Wl,--whole-archive "$inputs/usr/lib/libjulia-internal.a" -Wl,--no-whole-archive)
for dependency in "${deps[@]}"; do libs+=("$inputs/usr/lib/lib$dependency.a"); done
pass_objects=()
for pass in "${passes[@]}"; do pass_objects+=("$obj/$pass.o"); done
wasm=$out/worlds-$width.wasm
"$sdk/clang++" "${target[@]}" -o "$wasm" "$obj/main.o" "$obj/worlds.o" \
    "$WASI_JULIA_IMAGE" "$WASI_JULIA_DESCRIPTOR".{adapters,libs}.o "${pass_objects[@]}" \
    -Wl,--whole-archive "$inputs/usr/lib/libjulia-codegen.a" -Wl,--no-whole-archive \
    "${libs[@]}" "$llvm/lib/"libLLVM*.a -Wl,--export-table -Wl,--growable-table \
    -Wl,--export=__c_longjmp "${link[@]}"
printf 'worlds-%s raw_bytes=%s gzip_bytes=%s\n' "$width" "$(stat -c %s "$wasm")" \
    "$(gzip -n -6 -c "$wasm" | wc -c)"

stack=(--stack-size=8192 --wasm-stack-switching-stack-size=8192)
for mode in "${modes[@]}"; do
    if [[ $mode == stack ]]; then
        for tier in default --liftoff-only --no-liftoff; do
            flags=("${stack[@]}")
            if [[ $tier != default ]]; then flags+=("$tier"); fi
            echo "== $mode, width $width, tier $tier"
            "$node" "${flags[@]}" "$here/host.mjs" "$wasm" stack
        done
    else
        echo "== $mode, width $width"
        "$node" "${stack[@]}" "$here/host.mjs" "$wasm" "$mode"
    fi
done
