#!/usr/bin/env bash
# Foreign calls and callbacks from code compiled at run time: links the compiler profile
# with the fixture, its C oracles (jitffi.c) as a linked library named libjitffi, and a
# small image (image.jl), and runs the modes at one width.
set -euo pipefail

if [[ $# -lt 1 || ( $1 != 64 && $1 != 32 ) ]]; then
    echo "usage: $0 32|64 [mode[:arg]...]" >&2
    exit 2
fi
width=$1
shift
modes=("$@")
if [[ ${#modes[@]} == 0 ]]; then modes=(calls callbacks throws diagnostics measure); fi
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../../../.." && pwd)
: "${WASI_SDK:?Set WASI_SDK to the directory containing Clang and wasm-ld}"
: "${WASI_SYSROOT:?Set WASI_SYSROOT to the WASI sysroot}"
: "${WASI_LLVM:?Set WASI_LLVM to the width-matched WASI LLVM installation prefix}"
: "${WASI_JULIA_INPUTS:?Set WASI_JULIA_INPUTS to the width-matched Julia IR build directory}"
: "${WASI_JIT_OUTPUT:?Set WASI_JIT_OUTPUT to the output directory}"
: "${WASI_JULIA_FFI_WORK:?Set WASI_JULIA_FFI_WORK to the FFI work directory of the seed link (roots.rsp, *.functions, *.decl, *.data)}"
: "${WASI_JULIA_SEED_MODULE:?Set WASI_JULIA_SEED_MODULE to the seed stage module}"
: "${WASI_JULIA_SEED_HEAP:?Set WASI_JULIA_SEED_HEAP to the seed stage heap (stage.ji)}"
: "${WASI_JULIA_IMAGE_TOOL:?Set WASI_JULIA_IMAGE_TOOL to the native julia-image}"
: "${WASI_RUNTIME_LAYOUT:?Set WASI_RUNTIME_LAYOUT to the runtime layout of the IR build}"
node=${WASI_NODE:-node}
python=${WASI_PYTHON:-python3}
sdk=$WASI_SDK
llvm=$WASI_LLVM
inputs=$WASI_JULIA_INPUTS
work=$WASI_JULIA_FFI_WORK
out=$WASI_JIT_OUTPUT
obj=$out/ffi-obj-$width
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
link+=("-Wl,@$tree/contrib/wasi-link-flags.rsp")

passes=(pipeline llvm-simdloop llvm-ptls llvm-propagate-addrspaces llvm-alloc-opt llvm-alloc-helpers
    llvm-remove-addrspaces llvm-remove-ni llvm-julia-licm llvm-demote-float16 llvm-cpufeatures
    llvm-expand-atomic-modify llvm-gc-invariant-verifier llvm-final-gc-lowering llvm-final-gc-lowering-stock
    llvm-late-gc-lowering wasm-loop-poll wasm-frames wasm-jit wasm-jit-link)
# A pass object is compiled again when its source or a header of the tree is newer.
newest_header=$(ls -t "$tree"/src/*.h | head -1)
stale=()
for pass in "${passes[@]}"; do
    if [[ ! -f $obj/$pass.o || $tree/src/$pass.cpp -nt $obj/$pass.o || $newest_header -nt $obj/$pass.o ]]; then
        stale+=("$pass")
    fi
done
if [[ ${#stale[@]} != 0 ]]; then
    printf '%s\0' "${stale[@]}" |
        xargs -0 -P4 -I @ "$sdk/clang++" "${cpp[@]}" -c "$tree/src/@.cpp" -o "$obj/@.o"
fi
"$sdk/clang++" "${cpp[@]}" -c "$here/ffi.cpp" -o "$obj/ffi.o"
"$sdk/clang" "${c[@]}" -c "$here/main.c" -o "$obj/main.o"
# The C oracles, compiled as any C library linked into the module is.
"$sdk/clang" "${target[@]}" -O2 -c "$here/jitffi.c" -o "$obj/jitffi.o"
rm -f "$obj/libjitffi.a"
"$sdk/llvm-ar" rcs "$obj/libjitffi.a" "$obj/jitffi.o"

# The image: image.jl's methods, compiled by the seed module's Julia and emitted as the
# image stages are (cli/wasm-image.mk). Built again only when an input changed.
stage=$out/ffi-image-stage-$width
features=+exception-handling,+tail-call
if [[ ! -f $stage/image.o || $here/image.jl -nt $stage/image.o ||
      $WASI_JULIA_SEED_MODULE -nt $stage/image.o || $WASI_JULIA_SEED_HEAP -nt $stage/image.o ||
      $WASI_JULIA_IMAGE_TOOL -nt $stage/image.o ]]; then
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

# The code size of img_add_loop in the image (measure mode compares the run-time method's).
"$sdk/llvm-objdump" -d "$stage"/emitted/*.o | awk '
    /^[0-9a-f]+ <.*>:$/ { if (name != "") sizes[name] = strtonum("0x" $1) - start
                          start = strtonum("0x" $1); name = substr($2, 2, length($2) - 3) }
    END { for (n in sizes) if (n ~ /^(julia|jfptr)_img_add_loop_/) printf "image %s code_bytes=%d\n", n, sizes[n] }' | sort

# The module's library descriptor and adapters, made as the seed link makes them
# (cli/wasm.mk) with libjitffi added: its functions, its data that Julia code looks up,
# and its C declarations.
ffi=$obj/ffi-work
mkdir -p "$ffi"
ffitool=$tree/contrib/wasm-ffi-libraries.py
# The driver's entry points that ffi.jl calls (driver.h) are listed with the library.
{ "$python" "$ffitool" symbols "$sdk/llvm-nm" "$obj/libjitffi.a"
  "$sdk/llvm-nm" --defined-only --format=just-symbols "$obj/ffi.o" | grep '^jitffi_'; } |
    LC_ALL=C sort -u > "$ffi/jitffi.functions"
printf '%s\n' "$here/ffi.jl" "$here/image.jl" > "$ffi/jitffi.sources"
"$python" "$ffitool" referenced-data "$sdk/llvm-readobj" "$obj/libjitffi.a" \
    --sources "$ffi/jitffi.sources" > "$ffi/jitffi.data"
"$node" "$tree/contrib/wasm-ffi-declarations.mjs" --cc "$sdk/clang" --names "$ffi/jitffi.functions" \
    --include jitffi.h --include driver.h -- "${target[@]}" -I"$here" > "$ffi/jitffi.decl"
"$node" "$tree/contrib/wasm-ffi-adapters.mjs" "$obj/main.o" "$obj/ffi.o" "$stage/image.o" \
    "$inputs/usr/lib/libjulia-codegen.a" "$inputs/usr/lib/libjulia-internal.a" \
    "$inputs"/usr/lib/lib{uv,utf8proc,gmp,mpfr,pcre2-8,dSFMT,z,zstd,target_parsing}.a \
    "$WASI_SYSROOT/lib/wasm$width-wasip1/libc.a" "$obj/libjitffi.a" > "$ffi/adapters.c"
"$sdk/clang" "${c[@]}" -fno-builtin -c "$ffi/adapters.c" -o "$ffi/adapters.o"

deps=(uv utf8proc gmp mpfr pcre2-8 dSFMT z zstd target_parsing)
libs=(-Wl,--whole-archive "$inputs/usr/lib/libjulia-internal.a" -Wl,--no-whole-archive)
for dependency in "${deps[@]}"; do libs+=("$inputs/usr/lib/lib$dependency.a"); done
pass_objects=()
for pass in "${passes[@]}"; do pass_objects+=("$obj/$pass.o"); done
# link_fixture OUTPUT.wasm EXTRA...
link_fixture() {
    local output=$1
    shift
    "$sdk/clang++" "${target[@]}" -o "$output" "$obj/main.o" "$obj/ffi.o" "$stage/image.o" \
        "$ffi/adapters.o" "$@" "${pass_objects[@]}" "$obj/jitffi.o" \
        -Wl,--whole-archive "$inputs/usr/lib/libjulia-codegen.a" -Wl,--no-whole-archive \
        "${libs[@]}" "$llvm/lib/"libLLVM*.a -Wl,--export-table -Wl,--growable-table \
        -Wl,--export=__c_longjmp "-Wl,@$work/roots.rsp" "${link[@]}"
}
# The probe keeps every function, with its linked type, for the descriptor.
link_fixture "$ffi/probe.wasm" -Wl,--no-gc-sections,--emit-relocs,--strip-debug
lib_aliases() { case $1 in julia) echo libjulia-internal,libjulia ;; libc) echo libc,liblibc ;; *) echo "lib$1" ;; esac; }
cpackages=(uv utf8proc gmp mpfr pcre2-8 dSFMT z zstd)
descriptor=(--roots "$work/roots.rsp" --library-data "$(lib_aliases julia)" "$work/julia.data"
    --library-data "$(lib_aliases jitffi)" "$ffi/jitffi.data")
declarations=("$ffi/jitffi.decl")
for l in libc "${cpackages[@]}"; do descriptor+=(--library-data "$(lib_aliases "$l")" "$work/$l.data"); done
for l in julia libc "${cpackages[@]}"; do
    descriptor+=(--library "$(lib_aliases "$l")" "$work/$l.functions")
    declarations+=("$work/$l.decl")
done
descriptor+=(--library "$(lib_aliases jitffi)" "$ffi/jitffi.functions")
"$python" "$ffitool" descriptor "$ffi/probe.wasm" "${descriptor[@]}" --declarations "${declarations[@]}" \
    > "$ffi/libraries.c"
"$sdk/clang" "${c[@]}" -fno-builtin -c "$ffi/libraries.c" -o "$ffi/libraries.o"
rm -f "$ffi/probe.wasm"
wasm=$out/ffi-$width.wasm
link_fixture "$wasm" "$ffi/libraries.o"
printf 'ffi-%s raw_bytes=%s\n' "$width" "$(stat -c %s "$wasm")"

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
