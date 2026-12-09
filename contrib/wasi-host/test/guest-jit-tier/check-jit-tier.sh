#!/usr/bin/env bash
# When code is compiled at run time: links the compiler profile with the tiering fixture
# (tier.cpp) and runs its modes at one width. The environment is check-jit-worlds.sh's;
# WASI_JULIA_IMAGE and WASI_JULIA_DESCRIPTOR may name a staged image with compiled code.
#   check-jit-tier.sh 32|64 [mode...]
# Modes: threshold loop llvmcall off min force failing redefine exceptions budget suppression
# (the default set), and for measurement:
#   cost                      interpreter entry cost with the policy under each --compile, and
#                             without the policy linked
#   workloads POLICY [isolated] [NAME]  first and later calls of tier.jl's workloads under a policy
#                             (off, min, auto, force); isolated counts Main's methods only
#   boot                      start under BOOT_COMPILE and evaluate 1 + 1
#   probe EXPR...             evaluate and show each expression
set -euo pipefail

if [[ $# -lt 1 || ( $1 != 64 && $1 != 32 ) ]]; then
    echo "usage: $0 32|64 [mode...]" >&2
    exit 2
fi
width=$1
shift
modes=("$@")
if [[ ${#modes[@]} == 0 ]]; then
    modes=(threshold loop llvmcall off min force failing redefine exceptions budget suppression)
fi
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../../../.." && pwd)
: "${WASI_SDK:?Set WASI_SDK to the directory containing Clang and wasm-ld}"
: "${WASI_SYSROOT:?Set WASI_SYSROOT to the WASI sysroot}"
: "${WASI_LLVM:?Set WASI_LLVM to the width-matched WASI LLVM installation prefix}"
: "${WASI_JULIA_INPUTS:?Set WASI_JULIA_INPUTS to the width-matched Julia IR build directory}"
: "${WASI_JIT_OUTPUT:?Set WASI_JIT_OUTPUT to the output directory}"
: "${WASI_JULIA_IMAGE:?Set WASI_JULIA_IMAGE to the image object}"
: "${WASI_JULIA_DESCRIPTOR:?Set WASI_JULIA_DESCRIPTOR to the descriptor object prefix}"
node=${WASI_NODE:-node}
sdk=$WASI_SDK
llvm=$WASI_LLVM
inputs=$WASI_JULIA_INPUTS
out=$WASI_JIT_OUTPUT
tag=${TIER_TAG:-tier}
obj=$out/$tag-obj-$width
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
    -lwasi-emulated-mman -lwasi-emulated-getpid -ldl "-Wl,@$tree/contrib/wasi-link-flags.rsp")
if [[ -f $WASI_SYSROOT/lib/wasm$width-wasip1/libwasi-emulated-pthread.a ]]; then
    link+=(-lwasi-emulated-pthread)
fi

passes=(pipeline llvm-simdloop llvm-ptls llvm-propagate-addrspaces llvm-alloc-opt llvm-alloc-helpers
    llvm-remove-addrspaces llvm-remove-ni llvm-julia-licm llvm-demote-float16 llvm-cpufeatures
    llvm-expand-atomic-modify llvm-gc-invariant-verifier llvm-final-gc-lowering llvm-final-gc-lowering-stock
    llvm-late-gc-lowering wasm-loop-poll wasm-frames wasm-jit wasm-jit-link wasm-jit-tier)
printf '%s\0' "${passes[@]}" |
    xargs -0 -P4 -I @ "$sdk/clang++" "${cpp[@]}" -c "$tree/src/@.cpp" -o "$obj/@.o"
"$sdk/clang++" "${cpp[@]}" -c "$here/tier.cpp" -o "$obj/tier.o"
for f in main cost baseline; do "$sdk/clang" "${c[@]}" -c "$here/$f.c" -o "$obj/$f.o"; done

deps=(uv utf8proc gmp mpfr pcre2-8 dSFMT z zstd target_parsing)
libs=(-Wl,--whole-archive "$inputs/usr/lib/libjulia-internal.a" -Wl,--no-whole-archive)
for dependency in "${deps[@]}"; do libs+=("$inputs/usr/lib/lib$dependency.a"); done
pass_objects=()
for pass in "${passes[@]}"; do pass_objects+=("$obj/$pass.o"); done
# link_fixture OUTPUT.wasm OBJECT...
link_fixture() {
    local output=$1
    shift
    "$sdk/clang++" "${target[@]}" -o "$output" "$obj/main.o" "$@" \
        "$WASI_JULIA_IMAGE" "$WASI_JULIA_DESCRIPTOR".{adapters,libs}.o \
        -Wl,--whole-archive "$inputs/usr/lib/libjulia-codegen.a" -Wl,--no-whole-archive \
        "${libs[@]}" "$llvm/lib/"libLLVM*.a -Wl,--export-table -Wl,--growable-table \
        -Wl,--export=__c_longjmp "${link[@]}"
    printf '%s raw_bytes=%s gzip_bytes=%s\n' "$(basename "$output" .wasm)" "$(stat -c %s "$output")" \
        "$(gzip -n -6 -c "$output" | wc -c)"
}
wasm=$out/$tag-$width.wasm
link_fixture "$wasm" "$obj/tier.o" "$obj/cost.o" "${pass_objects[@]}"
# The same, with the policy left out: its hooks resolve to nothing.
baseline_objects=()
for o in "${pass_objects[@]}"; do [[ $o == */wasm-jit-tier.o ]] || baseline_objects+=("$o"); done
baseline=$out/$tag-baseline-$width.wasm
if [[ " ${modes[*]} " == *" cost "* ]]; then
    link_fixture "$baseline" "$obj/baseline.o" "$obj/cost.o" "${baseline_objects[@]}"
fi

stack=(--stack-size=8192 --wasm-stack-switching-stack-size=8192)
run() { "$node" "${stack[@]}" "$here/host.mjs" "$@"; }
i=0
while [[ $i -lt ${#modes[@]} ]]; do
    mode=${modes[$i]}
    i=$((i + 1))
    case $mode in
    cost)
        calls=${TIER_COST_CALLS:-200000}
        echo "== cost, width $width, without the policy (--compile=min)"
        "$node" "${stack[@]}" "$here/host.mjs" "$baseline" cost "$calls"
        for boot in no min; do
            echo "== cost, width $width, --compile=$boot"
            BOOT_COMPILE=$boot run "$wasm" cost "$calls"
        done
        echo "== cost, width $width, --compile=yes, counting without promotion"
        BOOT_COMPILE=yes JULIA_WASM_TIER_THRESHOLD=4294967295 JULIA_WASM_TIER_LOOPS=0 run "$wasm" cost "$calls"
        ;;
    probe)
        run "$wasm" probe "${modes[@]:$i}"
        i=${#modes[@]}
        ;;
    workloads)
        policy=${modes[$i]}
        i=$((i + 1))
        extra=()
        if [[ ${modes[$i]:-} == isolated ]]; then extra=(isolated); i=$((i + 1)); fi
        case ${modes[$i]:-} in loop | fib | string | generic) extra+=("${modes[$i]}"); i=$((i + 1)) ;; esac
        echo "== workloads $policy ${extra[*]}, width $width"
        run "$wasm" workloads "$policy" "${extra[@]}"
        ;;
    *)
        echo "== $mode, width $width"
        run "$wasm" "$mode"
        ;;
    esac
done
