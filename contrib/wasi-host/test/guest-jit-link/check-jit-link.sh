#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 1 || ( $1 != 64 && $1 != 32 ) ]]; then
    echo "usage: $0 32|64" >&2
    exit 2
fi
width=$1
here=$(cd "$(dirname "$0")" && pwd)
: "${WASI_JULIA_INPUTS:?Set WASI_JULIA_INPUTS to the WASI LLVM build directory}"
: "${WASI_JIT_OUTPUT:?Set WASI_JIT_OUTPUT to the output directory}"
node=${WASI_NODE:-node}
out=$(realpath -m "$WASI_JIT_OUTPUT")
stage=$out/wasm$width
host=("$node" --stack-size=8192 --wasm-stack-switching-stack-size=8192 "$here/host.mjs")
make_fixture=(make -j4 -C "$WASI_JULIA_INPUTS/cli" WASI_FIXTURE_ARCH="wasm$width" WASI_NODE="$node")

"${make_fixture[@]}" WASI_FIXTURE_DIR="$stage" wasm-fixture-jit-control
ln -sfn "wasm$width/jit-control.wasm" "$out/control-$width.wasm"
ln -sfn "wasm$width/jit-control-fixed.wasm" "$out/control-fixed-$width.wasm"
"${host[@]}" "$out/control-$width.wasm" control retry
"${host[@]}" "$out/control-fixed-$width.wasm" control exhausted
"$node" "$here/host-shape.mjs" "$width"

# The image checks link the seed of WASI_JULIA_PRODUCER, or WASI_JIT_IMAGE (guest-jit-image.sh).
if [[ -z ${WASI_JIT_IMAGE:-} && -z ${WASI_JULIA_PRODUCER:-} ]]; then
    exit 0
fi
: "${WASI_JULIA_LEAN_INPUTS:?Set WASI_JULIA_LEAN_INPUTS to the compiler-free runtime build directory}"
: "${WASI_BASELINE_HEADERS:?Set WASI_BASELINE_HEADERS to the baseline Julia source directory}"
. "$here/../guest-jit-image.sh"
jit_image_args 0
image_args=("${jit_args[@]}")
"${make_fixture[@]}" WASI_FIXTURE_DIR="$stage" wasm-fixture-jit-methods "${image_args[@]}"
lean_make=(make -j4 -C "$WASI_JULIA_LEAN_INPUTS/cli" WASI_FIXTURE_ARCH="wasm$width" WASI_NODE="$node")
"${lean_make[@]}" WASI_FIXTURE_DIR="$stage/lean" wasm-fixture-jit-lean "${image_args[@]}"
# The module records its file name, so both links write jit-lean.wasm.
"${lean_make[@]}" WASI_FIXTURE_DIR="$stage/baseline" wasm-fixture-jit-lean \
    WASI_BASELINE_HEADERS="$(realpath "$WASI_BASELINE_HEADERS")" "${image_args[@]}"
lean=$out/lean-$width.wasm
compiler=$out/compiler-$width.wasm
ln -sfn "wasm$width/lean/jit-lean.wasm" "$lean"
ln -sfn "wasm$width/jit-methods.wasm" "$compiler"
cmp "$lean" "$stage/baseline/jit-lean.wasm"
for file in "$lean" "$compiler"; do
    printf '%s raw_bytes=%s gzip_bytes=%s\n' "$(basename "$file" .wasm)" "$(stat -Lc %s "$file")" \
        "$(gzip -n -6 < "$file" | wc -c)"
done
"$node" "$here/lean.mjs" "$lean" "$compiler"
"${host[@]}" "$lean" lean legacy
"${host[@]}" "$compiler" methods legacy
"${host[@]}" "$compiler" methods run
"${host[@]}" "$compiler" methods interrupt
"${host[@]}" "$compiler" methods retry
