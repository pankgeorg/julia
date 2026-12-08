#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
# Usage: check.sh WASI_BUILD SCRATCH [BASELINE_SEED]
set -euo pipefail

build=$(realpath "$1")
out=$(realpath -m "$2")
baseline=${3:-}
here=$(realpath "$(dirname "$0")")
tree=$(realpath "$here/../../../..")
cli="$build/cli"
setting() {
    make -s --no-print-directory -C "$cli" "print-$1" | sed -n "s/^$1=//p"
}
arch=$(setting ARCH)
node=$(setting WASI_NODE)
tool=$(setting WASI_JULIA_IMAGE)
bindir=$(setting WASI_TOOLCHAIN_BINDIR)
linkdir="$cli/wasm-release"
seed="$linkdir/stage0/julia.wasm"
layout="$linkdir/runtime-layout.txt"
features=+exception-handling,+tail-call
mkdir -p "$out"

run() {
    local module=$1
    shift
    (cd "$tree/base" && "$node" --stack-size=16384 --wasm-stack-switching-stack-size=16384 \
        "$tree/contrib/wasi-host/run.mjs" --dir=/ --env=JULIA_NUM_THREADS=1 \
        "$module" --startup-file=no "$@")
}

compile() {
    local guest=$1 dest=$2 fixture=$3 mode=${4:-runtime}
    mkdir -p "$dest"
    rm -f "$dest/input.a" "$dest/input.ji"
    printf 'const fixture_mode = :%s\nCore.include(Main, "%s/%s.jl")\nCore.include(Main, "%s/collect.jl")\n' \
        "$mode" "$here" "$fixture" "$here" > "$dest/build.jl"
    run "$guest" -J "$(dirname "$guest")/stage.ji" --compile=min -C "native,$features" --compress-sysimage=no \
        --output-unopt-bc "$dest/input.a" --output-ji "$dest/input.ji" "$dest/build.jl" || return
    test -s "$dest/input.a" && test -s "$dest/input.ji"
}

emit() {
    local dest=$1
    rm -rf "$dest/emitted"
    "$tool" emit --runtime-layout "$layout" --heap "$dest/input.ji" "$arch-unknown-wasip1" \
        generic "$features" 2 0 "$dest/input.a" "$dest/emitted" object
    "$tool" verify "$dest/emitted/manifest.json" "$arch" "$layout"
}

link() {
    local dest=$1
    shift
    make -j4 -C "$cli" wasm-command JULIACODEGEN=none WASI_MODE=release \
        WASI_IMAGE_STAGE_DIR="$out/link" WASI_IMAGE_MANIFEST="$dest/emitted/manifest.json" "$@" || return
    cp "$out/link/julia.wasm" "$dest/julia.wasm"
}

expect_failure() {
    local log=$1 message=$2
    shift 2
    if "$@" > "$log" 2>&1; then
        printf 'Unexpected success; expected %s\n' "$message" >&2
        return 1
    fi
    if ! rg -F "$message" "$log"; then
        cat "$log" >&2
        return 1
    fi
}

positive="$out/positive"
compile "$seed" "$positive" image
mkdir -p "$positive/ir"
(cd "$positive/ir" && "$bindir/llvm-ar" x "$positive/input.a")
for member in "$positive/ir"/text*.bc; do
    "$bindir/llvm-dis" "$member" -o -
done > "$positive/ir.ll"
rg 'call .*@jl_cfunction_with_sparams\(' "$positive/ir.ll" > "$positive/pool-calls"
test "$(wc -l < "$positive/pool-calls")" -eq 6
rg '^define .*@jlcapi_' "$positive/ir.ll"
emit "$positive"
link "$positive"
run "$positive/julia.wasm" --compile=min "$here/run.jl" | tee "$positive/run.log"
rg -Fx "compiled callback types: ok" "$positive/run.log"

mkdir -p "$out/runtime" "$out/libc" "$out/late"
expect_failure "$out/runtime/build.log" "alloc_string is declared variadic, but its linked definition is non-variadic" \
    compile "$seed" "$out/runtime" invalid runtime
expect_failure "$out/libc/build.log" "strlen is declared variadic, but its linked definition is non-variadic" \
    compile "$seed" "$out/libc" invalid libc
compile "$seed" "$out/late" invalid late
emit "$out/late"
expect_failure "$out/late/link.log" "strlen is declared variadic, but its linked definition is non-variadic" \
    link "$out/late" wasi_aliases_libc=libc,liblibc,libfixture

if [[ -n $baseline ]]; then
    control="$out/control"
    compile "$baseline" "$control" invalid runtime
    emit "$control"
    link "$control"
    printf 'CallbackTypes.bad(UInt(1))\n' > "$control/run.jl"
    expect_failure "$control/run.log" "function signature mismatch" \
        run "$control/julia.wasm" --compile=min "$control/run.jl"
fi
