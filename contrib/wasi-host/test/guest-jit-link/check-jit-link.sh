#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 1 || ( $1 != 64 && $1 != 32 ) ]]; then
    echo "usage: $0 32|64" >&2
    exit 2
fi
width=$1
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../../../.." && pwd)
: "${WASI_SDK:?Set WASI_SDK to the directory containing Clang and wasm-ld}"
: "${WASI_SYSROOT:?Set WASI_SYSROOT to the WASI sysroot}"
: "${WASI_LLVM:?Set WASI_LLVM to the width-matched WASI LLVM installation prefix}"
: "${WASI_JULIA_INPUTS:?Set WASI_JULIA_INPUTS to the width-matched Julia IR build directory}"
: "${WASI_JIT_OUTPUT:?Set WASI_JIT_OUTPUT to the output directory}"
node=${WASI_NODE:-node}
obj=$WASI_JIT_OUTPUT/obj-$width
mkdir -p "$obj"
sdk=$WASI_SDK
llvm=$WASI_LLVM
inputs=$WASI_JULIA_INPUTS
out=$WASI_JIT_OUTPUT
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
host=("$node" --stack-size=8192 --wasm-stack-switching-stack-size=8192 "$here/host.mjs")
maxmem=4294967296
other=64
if [[ $width == 64 ]]; then maxmem=17179869184; other=32; fi
link=(-Wl,-z,stack-size=8388608 "-Wl,--max-memory=$maxmem" -Wl,--export=__stack_pointer
    -Wl,--error-limit=0 -lsetjmp -lwasi-emulated-signal -lwasi-emulated-process-clocks
    -lwasi-emulated-mman -lwasi-emulated-getpid -ldl)
# Some sysroots package the single-thread pthread implementation separately (cli/wasm.mk).
if [[ -f $WASI_SYSROOT/lib/wasm$width-wasip1/libwasi-emulated-pthread.a ]]; then
    link+=(-lwasi-emulated-pthread)
fi
jit_link=(-Wl,--export-table -Wl,--growable-table)

"$sdk/clang++" "${cpp[@]}" -c "$tree/src/wasm-jit-link.cpp" -o "$obj/link.o"
"$sdk/clang" "${target[@]}" -O2 -c "$here/control-object.c" -o "$obj/control.o"
"$sdk/clang" --target=wasm"$other"-wasip1 --sysroot="$WASI_SYSROOT" -O2 \
    -c "$here/control-object.c" -o "$obj/other-width.o"
python3 "$here/malformed-objects.py" "$obj/control.o" "$obj"
python3 "$here/oversized-module.py" "$width" "$obj/oversized-module.o"
"$sdk/clang++" "${cpp[@]}" --embed-dir="$obj" -c "$here/control.cpp" -o "$obj/control-main.o"
"$sdk/clang++" "${target[@]}" -o "$out/control-$width.wasm" "$obj/control-main.o" "$obj/link.o" \
    "$llvm/lib/"libLLVM*.a "${jit_link[@]}" "${link[@]}"
"${host[@]}" "$out/control-$width.wasm" control retry
"$sdk/clang++" "${target[@]}" -o "$out/control-fixed-$width.wasm" "$obj/control-main.o" "$obj/link.o" \
    "$llvm/lib/"libLLVM*.a -Wl,--export-table "${link[@]}"
"${host[@]}" "$out/control-fixed-$width.wasm" control exhausted
"$node" "$here/host-shape.mjs" "$width"

if [[ -z ${WASI_JULIA_IMAGE:-} ]]; then
    exit 0
fi
: "${WASI_JULIA_DESCRIPTOR:?Set WASI_JULIA_DESCRIPTOR to the descriptor object prefix}"
: "${WASI_JULIA_LEAN_INPUTS:?Set WASI_JULIA_LEAN_INPUTS to the lean runtime build directory}"
: "${WASI_JULIA_LEAN_DESCRIPTOR:?Set WASI_JULIA_LEAN_DESCRIPTOR to the lean descriptor object prefix}"
: "${WASI_BASELINE_HEADERS:?Set WASI_BASELINE_HEADERS to the baseline Julia source directory}"

passes=(pipeline llvm-simdloop llvm-ptls llvm-propagate-addrspaces llvm-alloc-opt llvm-alloc-helpers
    llvm-remove-addrspaces llvm-remove-ni llvm-julia-licm llvm-demote-float16 llvm-cpufeatures
    llvm-expand-atomic-modify llvm-gc-invariant-verifier llvm-final-gc-lowering llvm-final-gc-lowering-stock
    llvm-late-gc-lowering wasm-loop-poll wasm-frames wasm-jit wasm-jit-tier)
printf '%s\0' "${passes[@]}" |
    xargs -0 -P4 -I @ "$sdk/clang++" "${cpp[@]}" -c "$tree/src/@.cpp" -o "$obj/@.o"
"$sdk/clang++" "${cpp[@]}" -c "$here/methods.cpp" -o "$obj/methods.o"
"$sdk/clang" "${c[@]}" -DCHECK_RUNTIME_CODEGEN -c "$here/main.c" -o "$obj/compiler-main.o"

link+=("-Wl,@$tree/contrib/wasi-link-flags.rsp")
deps=(uv utf8proc gmp mpfr pcre2-8 dSFMT z zstd target_parsing)
archives() {
    local prefix=$1
    libs=(-Wl,--whole-archive "$prefix/usr/lib/libjulia-internal.a" -Wl,--no-whole-archive)
    for dependency in "${deps[@]}"; do libs+=("$prefix/usr/lib/lib$dependency.a"); done
}
archives "$inputs"
pass_objects=()
for pass in "${passes[@]}"; do pass_objects+=("$obj/$pass.o"); done
"$sdk/clang++" "${target[@]}" -o "$out/compiler-$width.wasm" "$obj/compiler-main.o" "$obj/methods.o" \
    "$WASI_JULIA_IMAGE" "$WASI_JULIA_DESCRIPTOR".{adapters,libs}.o "$obj/link.o" "${pass_objects[@]}" \
    -Wl,--whole-archive "$inputs/usr/lib/libjulia-codegen.a" -Wl,--no-whole-archive \
    "${libs[@]}" "$llvm/lib/"libLLVM*.a "${jit_link[@]}" -Wl,--export=__c_longjmp "${link[@]}"

archives "$WASI_JULIA_LEAN_INPUTS"
for variant in lean baseline; do
    src=$tree/src
    if [[ $variant == baseline ]]; then src=$WASI_BASELINE_HEADERS; fi
    "$sdk/clang" -I"$src" -I"$src/support" -I"$src/flisp" "${c[@]}" \
        -c "$here/main.c" -o "$obj/$variant-main.o"
    mkdir -p "$obj/$variant"
    "$sdk/clang++" "${target[@]}" -o "$obj/$variant/julia.wasm" "$obj/$variant-main.o" \
        "$WASI_JULIA_IMAGE" "$WASI_JULIA_LEAN_DESCRIPTOR".{adapters,libs}.o "${libs[@]}" "${link[@]}"
    mv "$obj/$variant/julia.wasm" "$out/$variant-$width.wasm"
done
cmp "$out/lean-$width.wasm" "$out/baseline-$width.wasm"
for profile in lean compiler; do
    printf '%s raw_bytes=%s gzip_bytes=%s\n' "$profile" "$(stat -c %s "$out/$profile-$width.wasm")" \
        "$(gzip -n -6 -c "$out/$profile-$width.wasm" | wc -c)"
done
"$node" "$here/lean.mjs" "$out/lean-$width.wasm" "$out/compiler-$width.wasm"
"${host[@]}" "$out/lean-$width.wasm" lean legacy
"${host[@]}" "$out/compiler-$width.wasm" methods legacy
"${host[@]}" "$out/compiler-$width.wasm" methods run
"${host[@]}" "$out/compiler-$width.wasm" methods interrupt
"${host[@]}" "$out/compiler-$width.wasm" methods retry
