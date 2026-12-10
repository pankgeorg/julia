#!/usr/bin/env bash
# When code is compiled at run time: links the compiler profile with the tiering fixture
# (tier.cpp, make goal wasm-fixture-jit-tier) and runs its modes at one width, each in a
# fresh process.
#   check-jit-tier.sh 32|64 [mode...]
# Modes: threshold loop llvmcall off min force failing redefine exceptions budget suppression
# producer inherited bounded interrupt oldworld (the default set), and for measurement:
#   cost                      interpreter entry cost under --compile=no, min, and yes while
#                             counting without promotion
#   workloads POLICY [isolated] [NAME]  first and later calls of tier.jl's workloads under a policy
#                             (off, min, auto, force); isolated counts Main's methods only
#   boot                      start under BOOT_COMPILE and evaluate 1 + 1
#   probe EXPR...             evaluate and show each expression
# The image is the seed of the IR-only build WASI_JULIA_PRODUCER, or the relocated image object
# WASI_JIT_IMAGE, for example a staged image's with compiled code (guest-jit-image.sh);
# WASI_JIT_TAG names the output (default "tier").
set -euo pipefail

if [[ $# -lt 1 || ( $1 != 64 && $1 != 32 ) ]]; then
    echo "usage: $0 32|64 [mode...]" >&2
    exit 2
fi
width=$1
shift
modes=("$@")
if [[ ${#modes[@]} == 0 ]]; then
    modes=(threshold loop llvmcall off min force failing redefine exceptions budget suppression
        producer inherited bounded interrupt oldworld)
fi
here=$(cd "$(dirname "$0")" && pwd)
: "${WASI_JULIA_INPUTS:?Set WASI_JULIA_INPUTS to the runtime-codegen build directory}"
: "${WASI_JIT_OUTPUT:?Set WASI_JIT_OUTPUT to the output directory}"
node=${WASI_NODE:-node}
out=$(realpath -m "$WASI_JIT_OUTPUT")
tag=${WASI_JIT_TAG:-tier}
dir=$out/$tag-wasm$width
. "$here/../guest-jit-image.sh"
jit_image_args 0
make -j4 -C "$WASI_JULIA_INPUTS/cli" wasm-fixture-jit-tier WASI_FIXTURE_ARCH="wasm$width" \
    WASI_FIXTURE_DIR="$dir" WASI_NODE="$node" "${jit_args[@]}"
wasm=$out/$tag-$width.wasm
ln -sfn "$tag-wasm$width/jit-tier.wasm" "$wasm"
printf '%s raw_bytes=%s gzip_bytes=%s\n' "$tag-$width" "$(stat -L -c %s "$wasm")" \
    "$(gzip -n -6 -c "$wasm" | wc -c)"

stack=(--stack-size=8192 --wasm-stack-switching-stack-size=8192)
run() { "$node" "${stack[@]}" "$here/host.mjs" "$wasm" "$@"; }
i=0
while [[ $i -lt ${#modes[@]} ]]; do
    mode=${modes[$i]}
    i=$((i + 1))
    case $mode in
    cost)
        calls=${TIER_COST_CALLS:-200000}
        for boot in no min; do
            echo "== cost, width $width, --compile=$boot"
            BOOT_COMPILE=$boot run cost "$calls"
        done
        echo "== cost, width $width, --compile=yes, counting without promotion"
        BOOT_COMPILE=yes JULIA_WASM_TIER_THRESHOLD=4294967295 JULIA_WASM_TIER_LOOPS=0 run cost "$calls"
        ;;
    probe)
        run probe "${modes[@]:$i}"
        i=${#modes[@]}
        ;;
    workloads)
        policy=${modes[$i]}
        i=$((i + 1))
        extra=()
        if [[ ${modes[$i]:-} == isolated ]]; then extra=(isolated); i=$((i + 1)); fi
        case ${modes[$i]:-} in loop | fib | string | generic) extra+=("${modes[$i]}"); i=$((i + 1)) ;; esac
        echo "== workloads $policy ${extra[*]}, width $width"
        run workloads "$policy" "${extra[@]}"
        ;;
    *)
        echo "== $mode, width $width"
        run "$mode"
        ;;
    esac
done
