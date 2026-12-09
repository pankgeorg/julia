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
: "${WASI_JULIA_INPUTS:?Set WASI_JULIA_INPUTS to the runtime-codegen build directory}"
: "${WASI_JIT_OUTPUT:?Set WASI_JIT_OUTPUT to the output directory}"
: "${WASI_JULIA_IMAGE:?Set WASI_JULIA_IMAGE to the seed image object}"
node=${WASI_NODE:-node}
out=$(realpath -m "$WASI_JIT_OUTPUT")
link_fixture() {
    local dir=$1
    shift
    make -j4 -C "$WASI_JULIA_INPUTS/cli" wasm-fixture-jit-worlds \
        WASI_FIXTURE_ARCH="wasm$width" WASI_FIXTURE_DIR="$dir" WASI_NODE="$node" "$@"
    local wasm=$dir/jit-worlds.wasm
    printf '%s raw_bytes=%s gzip_bytes=%s\n' "$(basename "$wasm" .wasm)" "$(stat -c %s "$wasm")" \
        "$(gzip -n -6 -c "$wasm" | wc -c)"
}
wasm=$out/worlds-$width.wasm
link_fixture "$out/wasm$width" WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS="$(realpath "$WASI_JULIA_IMAGE")"
ln -sfn "wasm$width/jit-worlds.wasm" "$wasm"

# A small image with compiled code (image.jl), written by the seed module's Julia and
# emitted as its stages are (cli/wasm-image.mk).
if [[ " ${modes[*]} " == *" image "* ]]; then
    : "${WASI_JULIA_SEED_MODULE:?Set WASI_JULIA_SEED_MODULE to the seed stage module, for the image mode}"
    : "${WASI_JULIA_SEED_HEAP:?Set WASI_JULIA_SEED_HEAP to the seed stage heap (stage.ji), for the image mode}"
    : "${WASI_JULIA_IMAGE_TOOL:?Set WASI_JULIA_IMAGE_TOOL to the native julia-image, for the image mode}"
    : "${WASI_RUNTIME_LAYOUT:?Set WASI_RUNTIME_LAYOUT to the runtime layout of the IR build, for the image mode}"
    stage=$out/image-stage-$width
    features=+exception-handling,+tail-call
    rm -rf "$stage"
    mkdir -p "$stage"
    (cd "$tree/base" && "$node" --stack-size=16384 --wasm-stack-switching-stack-size=16384 \
        "$tree/contrib/wasi-host/run.mjs" --dir=/ --env=JULIA_NUM_THREADS=1 "$WASI_JULIA_SEED_MODULE" \
        -J "$WASI_JULIA_SEED_HEAP" --compile=min -C "native,$features" --startup-file=no --compress-sysimage=no -g1 -O1 \
        --output-unopt-bc "$stage/stage.a" --output-ji "$stage/stage.ji" "$here/image.jl")
    "$WASI_JULIA_IMAGE_TOOL" emit --runtime-layout "$WASI_RUNTIME_LAYOUT" --heap "$stage/stage.ji" \
        "wasm$width-unknown-wasip1" generic "$features" 2 0 "$stage/stage.a" "$stage/emitted" object
    link_fixture "$out/wasm$width/image" WASI_IMAGE_OBJECTS= WASI_IMAGE_MANIFEST="$stage/emitted/manifest.json" \
        WASI_JULIA_IMAGE="$WASI_JULIA_IMAGE_TOOL"
    ln -sfn "wasm$width/image/jit-worlds.wasm" "$out/worlds-image-$width.wasm"
fi

stack=(--stack-size=8192 --wasm-stack-switching-stack-size=8192)
for mode in "${modes[@]}"; do
    if [[ $mode == stack ]]; then
        for tier in default --liftoff-only --no-liftoff; do
            flags=("${stack[@]}")
            if [[ $tier != default ]]; then flags+=("$tier"); fi
            echo "== $mode, width $width, tier $tier"
            "$node" "${flags[@]}" "$here/host.mjs" "$wasm" stack
        done
    elif [[ $mode == image ]]; then
        echo "== $mode, width $width"
        "$node" "${stack[@]}" "$here/host.mjs" "$out/worlds-image-$width.wasm" "$mode"
    else
        echo "== $mode, width $width"
        "$node" "${stack[@]}" "$here/host.mjs" "$wasm" "$mode"
    fi
done
