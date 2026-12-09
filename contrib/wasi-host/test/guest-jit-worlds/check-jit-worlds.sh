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
    llvm-late-gc-lowering wasm-loop-poll wasm-frames wasm-jit wasm-jit-link wasm-jit-tier)
printf '%s\0' "${passes[@]}" |
    xargs -0 -P4 -I @ "$sdk/clang++" "${cpp[@]}" -c "$tree/src/@.cpp" -o "$obj/@.o"
"$sdk/clang++" "${cpp[@]}" -c "$here/worlds.cpp" -o "$obj/worlds.o"
"$sdk/clang++" "${cpp[@]}" -c "$here/../guest-jit-eh/eh.cpp" -o "$obj/eh.o"
"$sdk/clang" "${c[@]}" -c "$here/main.c" -o "$obj/main.o"

link+=("-Wl,@$tree/contrib/wasi-link-flags.rsp")
deps=(uv utf8proc gmp mpfr pcre2-8 dSFMT z zstd target_parsing)
libs=(-Wl,--whole-archive "$inputs/usr/lib/libjulia-internal.a" -Wl,--no-whole-archive)
for dependency in "${deps[@]}"; do libs+=("$inputs/usr/lib/lib$dependency.a"); done
pass_objects=()
for pass in "${passes[@]}"; do pass_objects+=("$obj/$pass.o"); done
# link_fixture IMAGE.o OUTPUT.wasm
link_fixture() {
    "$sdk/clang++" "${target[@]}" -o "$2" "$obj/main.o" "$obj/worlds.o" "$obj/eh.o" \
        "$1" "$WASI_JULIA_DESCRIPTOR".{adapters,libs}.o "${pass_objects[@]}" \
        -Wl,--whole-archive "$inputs/usr/lib/libjulia-codegen.a" -Wl,--no-whole-archive \
        "${libs[@]}" "$llvm/lib/"libLLVM*.a -Wl,--export-table -Wl,--growable-table \
        -Wl,--export=__c_longjmp "${link[@]}"
    printf '%s raw_bytes=%s gzip_bytes=%s\n' "$(basename "$2" .wasm)" "$(stat -c %s "$2")" \
        "$(gzip -n -6 -c "$2" | wc -c)"
}
wasm=$out/worlds-$width.wasm
link_fixture "$WASI_JULIA_IMAGE" "$wasm"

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
if [[ -n ${stage:-} && ( ! -f $stage/image.o || $here/image.jl -nt $stage/image.o ||
      $WASI_JULIA_SEED_MODULE -nt $stage/image.o || $WASI_JULIA_SEED_HEAP -nt $stage/image.o ||
      $WASI_JULIA_IMAGE_TOOL -nt $stage/image.o ) ]]; then
    rm -rf "$stage"
    mkdir -p "$stage"
    (cd "$tree/base" && "$node" --stack-size=16384 --wasm-stack-switching-stack-size=16384 \
        "$tree/contrib/wasi-host/run.mjs" --dir=/ --env=JULIA_NUM_THREADS=1 "$WASI_JULIA_SEED_MODULE" \
        -J "$WASI_JULIA_SEED_HEAP" --compile=min -C "native,$features" --startup-file=no --compress-sysimage=no -g1 -O1 \
        --output-unopt-bc "$stage/stage.a" --output-ji "$stage/stage.ji" "$here/image.jl")
    "$WASI_JULIA_IMAGE_TOOL" emit --runtime-layout "$WASI_RUNTIME_LAYOUT" --heap "$stage/stage.ji" \
        "wasm$width-unknown-wasip1" generic "$features" 2 0 "$stage/stage.a" "$stage/emitted" object
    "$tree/contrib/link-wasm-image.sh" "$WASI_JULIA_IMAGE_TOOL" "$sdk/wasm-ld" "wasm$width" \
        "$WASI_RUNTIME_LAYOUT" "$stage/emitted/manifest.json" "$stage/image.o"
fi
if [[ -n ${stage:-} ]]; then
    link_fixture "$stage/image.o" "$out/worlds-image-$width.wasm"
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
