# This file is a part of Julia. License is MIT: https://julialang.org/license

# Sourced by the run-time compiler checks to choose their image. WASI_JIT_IMAGE, a relocated
# image object, is used when set. Otherwise the image is a bootstrap stage of the IR-only build
# WASI_JULIA_PRODUCER (JULIACODEGEN=LLVM, same source and width), which its stage goal builds:
#   jit_image_args STAGE  sets jit_args, the make arguments that select the image for a fixture
#                         goal: stage 0 is the seed (julia-wasm-seed), 5 the library image
#                         (julia-wasm-image)
#   jit_seed_inputs       defaults WASI_JULIA_SEED_MODULE, WASI_JULIA_SEED_HEAP,
#                         WASI_JULIA_IMAGE_TOOL and WASI_RUNTIME_LAYOUT to the producer's seed
#   jit_setting NAME      a Make setting of the producer

jit_producer() {
    : "${WASI_JULIA_PRODUCER:?Set WASI_JULIA_PRODUCER to the IR-only build directory, or WASI_JIT_IMAGE to an image object}"
    jit_producer_dir=$(realpath "$WASI_JULIA_PRODUCER")
    make -j4 -C "$jit_producer_dir" "$1"
}

jit_setting() {
    make -s --no-print-directory -C "$jit_producer_dir" "print-$1" | sed -n "s/^$1=//p"
}

jit_image_args() {
    if [[ -n ${WASI_JIT_IMAGE:-} ]]; then
        jit_args=(WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS="$(realpath "$WASI_JIT_IMAGE")")
        return
    fi
    if [[ $1 == 5 ]]; then jit_producer julia-wasm-image; else jit_producer julia-wasm-seed; fi
    jit_args=(WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS= WASI_JULIA_PRODUCER="$jit_producer_dir"
        WASI_JULIA_IMAGE="$(command -v "$(jit_setting WASI_JULIA_IMAGE)")")
}

jit_seed_inputs() {
    if [[ -n ${WASI_JULIA_SEED_MODULE:-} && -n ${WASI_JULIA_SEED_HEAP:-} &&
          -n ${WASI_JULIA_IMAGE_TOOL:-} && -n ${WASI_RUNTIME_LAYOUT:-} ]]; then
        return
    fi
    [[ -n ${jit_producer_dir:-} ]] || jit_producer julia-wasm-seed
    local work
    work=$jit_producer_dir/cli/wasm-$(jit_setting JULIA_BUILD_MODE)
    : "${WASI_JULIA_SEED_MODULE:=$work/stage0/julia.wasm}"
    : "${WASI_JULIA_SEED_HEAP:=$work/stage0/stage.ji}"
    : "${WASI_RUNTIME_LAYOUT:=$work/runtime-layout.txt}"
    : "${WASI_JULIA_IMAGE_TOOL:=$(command -v "$(jit_setting WASI_JULIA_IMAGE)")}"
}
