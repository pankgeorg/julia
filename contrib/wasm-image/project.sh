#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
set -euo pipefail

fail() { echo "julia-wasm-image: $*" >&2; exit 1; }
usage="usage: julia-wasm-image PROJECT OUTPUT [--compiler=no|yes|both] [--precompile FILE] [--browser] [--allow-adapted] [--check]"
if [[ ${1:-} == --help ]]; then
    echo "$usage"
    echo "Use a matching native JULIA, a populated JULIA_DEPOT_PATH and Linux with unshare."
    echo "Run --check first. Allow 10+ GiB in TMPDIR. --allow-adapted accepts unverified inputs."
    exit 0
fi
[[ $# -ge 2 ]] || fail "$usage"
project=$1 out=$2 compiler=no hints= check=0 browser=0 adapted=no
shift 2
while (($#)); do
    case $1 in
        --compiler=no|--compiler=yes|--compiler=both) compiler=${1#*=} ;;
        --precompile) [[ $# -ge 2 && -f $2 ]] || fail "expected a precompile file"; hints=$2; shift ;;
        --allow-adapted) adapted=yes ;;
        --check) check=1 ;;
        --browser) browser=1 ;;
        *) fail "$usage" ;;
    esac
    shift
done

prefix=$(cd -- "$(dirname -- "$0")/@PREFIX_FROM_SCRIPT@" && pwd)
. "$prefix/@RECIPE@"
execdir=$prefix/@LIBEXEC_JULIA@
data=$(dirname "$wasi_share")
tools=$wasi_share/wasm-image
[[ -s $project/Project.toml && -s $project/Manifest.toml ]] || fail "need Project.toml and Manifest.toml"
[[ ! -e $out && ! -L $out ]] || fail "output already exists: $out"
[[ $out != -* && -n $out ]] || fail "expected an output path without a leading dash"
out=$(realpath -m -- "$out")
[[ $out != *[[:space:]]* && $out != *::* ]] || fail "use a prefix without whitespace or ::"
[[ $prefix != *::* && $hints != *::* && ${TMPDIR:-} != *::* ]] || fail "paths cannot contain ::"
parent=$(dirname "$out")
while [[ ! -e $parent ]]; do parent=$(dirname "$parent"); done
[[ -d $parent && -w $parent ]] || fail "output parent is not writable: $parent"
node=${NODE:-$wasi_node}
require_tool() {
    local tool path
    for tool; do
        path=$(type -P -- "$tool") && [[ -f $path && -x $path ]] || fail "missing executable: $tool"
    done
}
require_file() {
    local file
    for file; do
        [[ -f $file && -r $file ]] || fail "missing installed file: $file"
    done
}
check_link() (
    if [[ $1 == yes ]]; then
        [[ -x $execdir/wasi-link-compiler ]] ||
            fail "install application tools with WASI_IMAGE_COMPILER_BUILD for --compiler=$compiler"
        . "$wasi_share/compiler/app-tools.sh"
    else
        require_tool "$execdir/wasi-link"
    fi
    require_tool "$wasi_ld" "$wasi_nm" "$wasi_node" "$wasi_python" "${wasi_cc[0]}" "${wasi_cxx[0]}" \
        "$wasi_share/link-wasm-image.sh"
    require_file "$wasi_lib/loader_exe.o" "${wasi_runtime[@]}" "${wasi_archives[@]}" "${wasi_llvm[@]}" \
        "${wasi_c_sdk_archives[@]}" "$wasi_share"/{runtime-layout.txt,ffi/roots.rsp,wasi-link-flags.rsp} \
        "$wasi_share"/{wasm-ffi-adapters.mjs,wasm-ffi-libraries.py,check-wasm-locals.py}
    for lib in julia libc "${wasi_c_packages[@]}"; do
        require_file "$wasi_share/ffi/$lib".{functions,decl,data}
    done
)
require_tool unshare "${JULIA:-julia}" "$node" "$wasi_python" "$wasi_emitter" "$wasi_share/launcher.sh"
require_file "$wasi_producer" "$wasi_host" "$wasi_share"/{runtime-layout.txt,wasm-image-stage.py,wasm-split-data.py,verify-project.jl}
require_file "$tools"/{base.jl,collector.jl,stdlib.jl,stdlib-full.txt,stdlib-precompile.jl,precompile-roots.jl} \
    "$tools"/{prepare-project.jl,project.jl} "$tools/frontend-roots-$wasi_arch.txt"
if [[ $compiler != yes ]]; then check_link no; fi
if [[ $compiler != no ]]; then check_link yes; fi
if (( browser )); then require_tool tar; fi
isolate=(unshare --user --map-current-user --net)
"${isolate[@]}" true || fail "image builds require unprivileged user and network namespaces"
unset NODE_OPTIONS NODE_PATH NODE_COMPILE_CACHE
if (( ! check )); then
    echo "Stage 5 can take an hour or more and 10+ GiB scratch. Allow 12–23+ GiB of guest memory."
    echo "Stock Node limits wasm64 to 16 GiB. Only use trusted packages and precompile files."
fi
work=$(mktemp -d)
pending= active=
cleanup() {
    rm -rf -- "$work"
    if [[ -n $pending ]]; then rm -rf -- "$pending"; fi
}
interrupt() {
    trap '' HUP INT TERM
    if [[ -n $active ]]; then
        kill -s "$1" -- "-$active" 2>/dev/null || true
        wait "$active" 2>/dev/null || true
    fi
    echo "julia-wasm-image: interrupted by $1" >&2
    exit "$2"
}
trap cleanup EXIT
trap 'interrupt HUP 129' HUP
trap 'interrupt INT 130' INT
trap 'interrupt TERM 143' TERM
run() {
    local status=0
    # Each build step and its descendants share a private process group.
    set -m
    "$@" &
    active=$!
    wait "$active" || status=$?
    active=
    set +m
    return "$status"
}
depot=$work/depot
(( ! check )) || depot=
lookup=${JULIA_DEPOT_PATH-:}
JULIA_DEPOT_PATH=$work/host: JULIA_LOAD_PATH=@stdlib \
    run "${JULIA:-julia}" --startup-file=no --compiled-modules=existing --project=@stdlib \
    "$tools/prepare-project.jl" "$project" "$data" "$depot" "$lookup" "$wasi_arch" "$adapted" "${wasi_c_packages[@]}"
(( ! check )) || exit 0

mkdir -p -- "$(dirname "$out")"
pending=$(mktemp -d -- "$out.tmp.XXXXXXXX")
stage=$work/stage5
mkdir -p "$stage" "$work/root"
guest=/julia/share/julia
program=$guest/contrib/wasm-image
extra=()
user_roots=
if [[ -n $hints ]]; then
    extra+=("--copy=$hints::precompile.jl")
    user_roots=/julia/precompile.jl
fi
run_stage() {
    local log=$stage/$1.log
    echo "Stage 5 $1, log $log"
    if ! run "$wasi_python" "$wasi_share/wasm-image-stage.py" "$1" "$stage" "$log" "${@:2}"; then
        local saved
        saved=$(mktemp --suffix=."$1".log)
        cp "$log" "$saved"
        echo "Stage 5 $1 failed, log saved at $saved" >&2
        tail -40 "$log" >&2
        if grep -Eiq 'out of memory|OutOfMemory|memory access out of bounds|memory.grow|SIGKILL|WebAssembly.Exception' "$log"; then
            echo "Possible memory exhaustion. Check host RAM, the producer's WASI_MAX_MEMORY and Node's 16 GiB memory64 cap. For larger images use a higher-limit Node via NODE and rebuild the producer with WASI_MAX_MEMORY=0." >&2
        fi
        exit 1
    fi
}
guard=(--env=JULIA_PKG_OFFLINE=true --env=JULIA_PKG_SERVER=http://127.0.0.1:9
       --env=no_proxy=127.0.0.1,localhost --env=NO_PROXY=127.0.0.1,localhost)
for key in http_proxy https_proxy all_proxy HTTP_PROXY HTTPS_PROXY ALL_PROXY; do
    guard+=("--env=$key=http://127.0.0.1:9")
done
run_stage guest "$data" "$data/Compiler" \
    "--copy=$data/stdlib::share/julia/stdlib" "--copy=$tools::share/julia/contrib/wasm-image" \
    "${extra[@]}" "${isolate[@]}" "$wasi_share/launcher.sh" --node "$node" "$wasi_host" \
    "--image-dir=$work/root::/" --image-dir=@WASI_STAGE_SOURCES@::/julia \
    "--image-dir=$execdir::/julia/bin" "--image-dir=$depot::/depot" --image-dir=/dev::/dev \
    --image-dir=@WASI_STAGE_OUTPUT@::/julia/output --argv0=/julia/bin/julia-build.wasm \
    --reproducible-image --env=JULIA_NUM_THREADS=1 --env=JULIA_DEPOT_PATH=/depot \
    "${guard[@]}" \
    "$wasi_producer" -J /julia/bin/julia-producer.wasm --compile=min "-Cnative,$wasi_features" \
    --startup-file=no --compress-sysimage=no --warn-overwrite=yes --depwarn=no -g1 -O1 \
    --compiled-modules=existing --pkgimages=no --output-unopt-bc /julia/output/stage.a \
    --output-ji /julia/output/stage.ji -- "$program/stdlib.jl" "$program/stdlib-full.txt" \
    "$program/frontend-roots-$wasi_arch.txt" 8 "$program/project.jl" "" "$program/stdlib-precompile.jl" "$user_roots"
grep '^image:' "$stage/guest.log" || true
run_stage emit "$wasi_emitter" "$wasi_share/runtime-layout.txt" "$wasi_arch" "$wasi_features" "$wasi_optlevel"

install_image() {
    local dest=$1 link=$execdir/wasi-link entry=$wasi_lib path
    if [[ $2 == yes ]]; then
        link+=-compiler
        entry+=/compiler
    fi
    echo "Linking $dest"
    run "$link" --no-entry -o "$work/module.wasm" "$stage/emitted/manifest.json" "$entry/loader_exe.o"
    mkdir -p "$dest/bin" "$dest/share/julia"
    for path in "$work"/lib*.wasm; do
        [[ ! -f $path ]] || run mv "$path" "$dest/bin/"
    done
    run "$wasi_python" "$wasi_share/wasm-split-data.py" --chunk-size single "$work/module.wasm" "$dest/bin/julia.wasm"
    if [[ -d $prefix/share/wasi-libraries ]]; then
        run cp -R "$prefix/share/wasi-libraries" "$dest/share/"
    fi
    run cp -R "$prefix/etc" "$dest/"
    run cp -R "$(dirname "$wasi_host")" "$dest/share/"
    for path in "$data"/*; do
        [[ $path == "$wasi_share" ]] || run cp -R "$path" "$dest/share/julia/"
    done
    run cp -R "$depot/." "$dest/share/julia/"
    sed '/^self=/a\
: "${JULIA_PROJECT:=$dir/../share/julia/environments/image}"\
: "${WASM_HOST_OPTIONS:=--dir=/ --dir=$dir/../share/julia::/depot --host-env --allow-processes}"\
export JULIA_PROJECT' "$wasi_share/launcher.sh" >"$dest/bin/julia"
    chmod +x "$dest/bin/julia"
    mkdir "$work/verify-$2" "$work/root-$2"
    run "${isolate[@]}" "$wasi_share/launcher.sh" --node "$node" "$dest/share/wasi-host/run.mjs" \
        "--dir=$work/root-$2::/" "--dir=$dest::/julia" "--dir=$dest/share/julia::/depot" \
        "--dir=$work/verify-$2::/tmp" --argv0=/julia/bin/julia --env=HOME=/tmp \
        --env=JULIA_DEPOT_PATH=/tmp:/depot --env=JULIA_LOAD_PATH=@:@stdlib \
        --env=JULIA_PROJECT=/depot/environments/image "${guard[@]}" -- "$dest/bin/julia.wasm" \
        --startup-file=no --compiled-modules=existing --compile=min -e "$(<"$wasi_share/verify-project.jl")" "$2"
    if (( browser )); then
        mkdir "$dest/browser"
        ln "$dest"/bin/julia.wasm* "$dest/browser/"
        for path in "$dest"/bin/lib*.wasm; do
            [[ ! -f $path ]] || ln "$path" "$dest/browser/"
        done
        cp "$dest"/share/wasi-host/*.mjs "$dest/browser/"
        run tar --format=gnu --owner=0 --group=0 -cf "$dest/browser/julia-share.tar" -C "$dest" share/julia
    fi
}
if [[ $compiler == both ]]; then
    install_image "$pending/lean" no
    install_image "$pending/compiler" yes
else
    install_image "$pending" "$compiler"
fi
mv -Tn -- "$pending" "$out"
[[ ! -e $pending ]] || fail "output already exists: $out"
pending=
echo "Installed $out"
