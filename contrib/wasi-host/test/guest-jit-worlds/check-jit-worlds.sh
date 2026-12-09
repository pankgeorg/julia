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
image_modes=" ${modes[*]} "
if [[ $image_modes == *" image "* || $image_modes == *" eh"* ]]; then
    : "${WASI_JULIA_SEED_MODULE:?Set WASI_JULIA_SEED_MODULE to the seed stage module, for the image mode}"
    : "${WASI_JULIA_SEED_HEAP:?Set WASI_JULIA_SEED_HEAP to the seed stage heap (stage.ji), for the image mode}"
    : "${WASI_JULIA_IMAGE_TOOL:?Set WASI_JULIA_IMAGE_TOOL to the native julia-image, for the image mode}"
    : "${WASI_RUNTIME_LAYOUT:?Set WASI_RUNTIME_LAYOUT to the runtime layout of the IR build, for the image mode}"
    stage=$out/image-stage-$width
    features=+exception-handling,+tail-call
fi
# The image is built again only when its program, the seed or the tool changed.
manifest=${stage:+$stage/emitted/manifest.json}
if [[ -n ${stage:-} && ( ! -f $manifest || $here/image.jl -nt $manifest ||
      $WASI_JULIA_SEED_MODULE -nt $manifest || $WASI_JULIA_SEED_HEAP -nt $manifest ||
      $WASI_JULIA_IMAGE_TOOL -nt $manifest ) ]]; then
    rm -rf "$stage"
    mkdir -p "$stage"
    (cd "$tree/base" && "$node" --stack-size=16384 --wasm-stack-switching-stack-size=16384 \
        "$tree/contrib/wasi-host/run.mjs" --dir=/ --env=JULIA_NUM_THREADS=1 "$WASI_JULIA_SEED_MODULE" \
        -J "$WASI_JULIA_SEED_HEAP" --compile=min -C "native,$features" --startup-file=no --compress-sysimage=no -g1 -O1 \
        --output-unopt-bc "$stage/stage.a" --output-ji "$stage/stage.ji" "$here/image.jl")
    "$WASI_JULIA_IMAGE_TOOL" emit --runtime-layout "$WASI_RUNTIME_LAYOUT" --heap "$stage/stage.ji" \
        "wasm$width-unknown-wasip1" generic "$features" 2 0 "$stage/stage.a" "$stage/emitted" object
fi
if [[ -n ${stage:-} ]]; then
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
    elif [[ $mode == eh-fatal ]]; then
        # Each run fails one C++ allocation of the first request while it generates, links
        # or installs code: the process must end with the message, until a request makes
        # fewer allocations than that.
        for at in 1 10 100 1000 2000 3000 4000 5000 6000 7000 8000 9000 10000 20000 50000 100000 1000000; do
            echo "== $mode, width $width, allocation $at"
            set +e
            output=$(EH_FAIL_AT=$at "$node" "${stack[@]}" "$here/../guest-jit-eh/host.mjs" \
                "$out/worlds-image-$width.wasm" "$mode" 2>&1)
            status=$?
            set -e
            if [[ $status == 0 ]] && grep -q "eh-fatal: the request made fewer" <<< "$output"; then
                grep "eh-fatal:" <<< "$output"
                break
            fi
            if [[ $status == 0 ]] || ! grep -q "fatal: C++: out of memory during WASI runtime" <<< "$output"; then
                printf '%s\n' "$output" | tail -20
                echo "eh-fatal: allocation $at did not end the process with the message" >&2
                exit 1
            fi
            grep "fatal: C++" <<< "$output"
        done
    elif [[ $mode == eh-overrun ]]; then
        echo "== $mode, width $width"
        set +e
        output=$("$node" "${stack[@]}" "$here/../guest-jit-eh/host.mjs" "$out/worlds-image-$width.wasm" "$mode" 2>&1)
        status=$?
        set -e
        grep "eh-overrun:" <<< "$output" || true
        if [[ $status == 0 ]] || ! grep -q "RuntimeError: memory access out of bounds" <<< "$output"; then
            printf '%s\n' "$output" | tail -20
            echo "eh-overrun: the overrun did not trap" >&2
            exit 1
        fi
        echo "eh-overrun: trapped: $(grep -m1 -o 'RuntimeError: memory access out of bounds' <<< "$output")"
    elif [[ $mode == eh* ]]; then
        # The exceptions fixture (guest-jit-eh) runs on the image with compiled code;
        # ENGINE_STACK_KIB sets the engine stack it runs with and is told about.
        kib=${ENGINE_STACK_KIB:-8192}
        echo "== $mode, width $width, engine stack $kib KiB"
        ENGINE_STACK_KIB=$kib "$node" --stack-size="$kib" --wasm-stack-switching-stack-size="$kib" \
            "$here/../guest-jit-eh/host.mjs" "$out/worlds-image-$width.wasm" "$mode"
    elif [[ $mode == image ]]; then
        echo "== $mode, width $width"
        "$node" "${stack[@]}" "$here/host.mjs" "$out/worlds-image-$width.wasm" "$mode"
    else
        echo "== $mode, width $width"
        "$node" "${stack[@]}" "$here/host.mjs" "$wasm" "$mode"
    fi
done
