#!/usr/bin/env bash
# Foreign calls and callbacks from code compiled at run time: builds the fixture
# (wasm-fixture-jit-ffi: the compiler profile, the C oracles of jitffi.c as a linked
# library named libjitffi, and a small image of image.jl) and runs the modes at one width.
set -euo pipefail

if [[ $# -lt 1 || ( $1 != 64 && $1 != 32 ) ]]; then
    echo "usage: $0 32|64 [mode[:arg]...]" >&2
    exit 2
fi
width=$1
shift
here=$(cd "$(dirname "$0")" && pwd)
if [[ $# == 0 ]]; then
    set -- survey calls callbacks throws diagnostics measure
    if [[ -n ${INSTALL:-} ]]; then set -- "$@" refstruct; fi
fi
# refstruct uses full Base, including Sys and Experimental, absent from the seed.
modes=()
for mode in "$@"; do
    if [[ $mode == refstruct ]]; then
        : "${INSTALL:?Set INSTALL to an installed WASI Julia of the selected width}"
        NODE=${WASI_NODE:-${NODE:-node}} JULIA_WASM_TIER_THRESHOLD=1 \
            "$INSTALL/bin/julia" --startup-file=no --history-file=no \
            -e "@assert Sys.KERNEL === :WASI && Sys.WORD_SIZE == $width; include(ARGS[1])" "$here/refstruct.jl"
    else
        modes+=("$mode")
    fi
done
if [[ ${#modes[@]} == 0 ]]; then exit 0; fi
tree=$(cd "$here/../../../.." && pwd)
: "${WASI_JULIA_INPUTS:?Set WASI_JULIA_INPUTS to the runtime-codegen build directory}"
: "${WASI_JIT_OUTPUT:?Set WASI_JIT_OUTPUT to the output directory}"
# The seed stage of the IR-only build WASI_JULIA_PRODUCER, unless WASI_JULIA_SEED_MODULE,
# WASI_JULIA_SEED_HEAP, WASI_JULIA_IMAGE_TOOL and WASI_RUNTIME_LAYOUT give its parts.
. "$here/../guest-jit-image.sh"
jit_seed_inputs
node=${WASI_NODE:-node}
out=$(realpath -m "$WASI_JIT_OUTPUT")
mkdir -p "$out"

# The image: image.jl's methods, compiled by the seed module's Julia and emitted as the
# image stages are (cli/wasm-image.mk). Built again only when an input changed.
stage=$out/ffi-image-stage-$width
features=+exception-handling,+tail-call
manifest=$stage/emitted/manifest.json
if [[ ! -f $manifest || $here/image.jl -nt $manifest || $WASI_JULIA_SEED_MODULE -nt $manifest ||
      $WASI_JULIA_SEED_HEAP -nt $manifest || $WASI_JULIA_IMAGE_TOOL -nt $manifest ]]; then
    rm -rf "$stage"
    mkdir -p "$stage"
    (cd "$tree/base" && "$tree/contrib/wasi-host/launcher.sh" --node "$node" \
        "$tree/contrib/wasi-host/run.mjs" --dir=/ --env=JULIA_NUM_THREADS=1 "$WASI_JULIA_SEED_MODULE" \
        -J "$WASI_JULIA_SEED_HEAP" --compile=min -C "native,$features" --startup-file=no --compress-sysimage=no -g1 -O1 \
        --output-unopt-bc "$stage/stage.a" --output-ji "$stage/stage.ji" "$here/image.jl")
    "$WASI_JULIA_IMAGE_TOOL" emit --runtime-layout "$WASI_RUNTIME_LAYOUT" --heap "$stage/stage.ji" \
        "wasm$width-unknown-wasip1" generic "$features" 2 0 "$stage/stage.a" "$stage/emitted" object
fi

# The code size of img_add_loop in the image (measure mode compares the run-time method's).
toolchain=$(make -s --no-print-directory -C "$WASI_JULIA_INPUTS" print-WASI_TOOLCHAIN_PREFIX | sed 's/^[^=]*=//')
"${toolchain}llvm-objdump" -d "$stage"/emitted/*.o | awk '
    /^[0-9a-f]+ <.*>:$/ { if (name != "") sizes[name] = strtonum("0x" $1) - start
                          start = strtonum("0x" $1); name = substr($2, 2, length($2) - 3) }
    END { for (n in sizes) if (n ~ /^(julia|jfptr)_img_add_loop_/) printf "image %s code_bytes=%d\n", n, sizes[n] }' | sort

dir=$out/wasm$width
make -j4 -C "$WASI_JULIA_INPUTS/cli" wasm-fixture-jit-ffi WASI_FIXTURE_ARCH="wasm$width" WASI_FIXTURE_DIR="$dir" \
    WASI_NODE="$node" WASI_IMAGE_OBJECTS= WASI_IMAGE_MANIFEST="$manifest" WASI_JULIA_IMAGE="$WASI_JULIA_IMAGE_TOOL"
wasm=$dir/jit-ffi.wasm
printf 'jit-ffi raw_bytes=%s gzip_bytes=%s\n' "$(stat -c %s "$wasm")" "$(gzip -n -6 -c "$wasm" | wc -c)"

for mode in "${modes[@]}"; do
    name=${mode%%:*}
    arg=0
    if [[ $mode == *:* ]]; then arg=${mode#*:}; fi
    kib=${ENGINE_STACK_KIB:-8192}
    echo "== $name, width $width"
    if ! ENGINE_STACK_KIB=$kib "$node" --stack-size="$kib" --wasm-stack-switching-stack-size="$kib" \
            "$here/host.mjs" "$wasm" "$name" "$arg"; then
        echo "== $name, width $width: FAILED"
        failed=1
    fi
done
exit ${failed:-0}
