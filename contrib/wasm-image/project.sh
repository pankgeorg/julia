#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
set -euo pipefail

fail() { echo "julia-wasm-image: $*" >&2; exit 1; }
usage="usage: julia-wasm-image PROJECT OUTPUT [--compiler=no|yes|both] [--precompile FILE] [--browser] [--check]"
[[ ${1:-} != --help ]] || { echo "$usage"; exit 0; }
[[ $# -ge 2 ]] || fail "$usage"
project=$1 out=$2 compiler=no hints= check=0 browser=0
shift 2
while (($#)); do
    case $1 in
        --compiler=no|--compiler=yes|--compiler=both) compiler=${1#*=} ;;
        --precompile) [[ $# -ge 2 && -f $2 ]] || fail "expected a precompile file"; hints=$2; shift ;;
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
[[ $compiler == no || -x $execdir/wasi-link-compiler ]] ||
    fail "install application tools with WASI_IMAGE_COMPILER_BUILD for --compiler=$compiler"
[[ -s $project/Project.toml && -s $project/Manifest.toml ]] || fail "need Project.toml and Manifest.toml"
[[ ! -e $out && ! -L $out ]] || fail "output already exists: $out"
[[ $out != *[[:space:]]* && $out != *::* && $out != -* ]] || fail "use a prefix without whitespace, :: or a leading dash"
echo "Stage 5 can take an hour or more and 10+ GiB scratch. Allow 12–23+ GiB of guest memory."
echo "Stock Node limits wasm64 to 16 GiB. Only use trusted packages and precompile files."
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
depot=$work/depot
(( ! check )) || depot=
"${JULIA:-julia}" --startup-file=no --project=@stdlib "$tools/prepare-project.jl" "$project" \
    "$data" "$depot" "${wasi_c_packages[@]}"
(( ! check )) || exit 0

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
node=${NODE:-$wasi_node}
run_stage() {
    local log=$stage/$1.log
    echo "Stage 5 $1, log $log"
    if ! "$wasi_python" "$wasi_share/wasm-image-stage.py" "$1" "$stage" "$log" "${@:2}"; then
        tail -40 "$log" >&2
        if grep -Eiq 'out of memory|OutOfMemory|memory access out of bounds|memory.grow|SIGKILL|WebAssembly.Exception' "$log"; then
            echo "Possible memory exhaustion. Check host RAM, the producer's WASI_MAX_MEMORY and Node's 16 GiB memory64 cap. For larger images use a higher-limit Node via NODE and rebuild the producer with WASI_MAX_MEMORY=0." >&2
        fi
        exit 1
    fi
}
guard=()
for key in http_proxy https_proxy all_proxy HTTP_PROXY HTTPS_PROXY ALL_PROXY; do
    guard+=("--env=$key=http://127.0.0.1:9")
done
run_stage guest "$data" "$data/Compiler" \
    "--copy=$data/stdlib::share/julia/stdlib" "--copy=$tools::share/julia/contrib/wasm-image" \
    "${extra[@]}" "$wasi_share/launcher.sh" --node "$node" "$wasi_host" \
    "--image-dir=$work/root::/" --image-dir=@WASI_STAGE_SOURCES@::/julia \
    "--image-dir=$execdir::/julia/bin" "--image-dir=$depot::/depot" --image-dir=/dev::/dev \
    --image-dir=@WASI_STAGE_OUTPUT@::/julia/output --argv0=/julia/bin/julia-build.wasm \
    --reproducible-image --env=JULIA_NUM_THREADS=1 --env=JULIA_DEPOT_PATH=/depot \
    --env=JULIA_PKG_OFFLINE=true --env=JULIA_PKG_SERVER=http://127.0.0.1:9 \
    --env=no_proxy=127.0.0.1,localhost --env=NO_PROXY=127.0.0.1,localhost "${guard[@]}" \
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
    "$link" --no-entry -o "$work/module.wasm" "$stage/emitted/manifest.json" "$entry/loader_exe.o"
    mkdir -p "$dest/bin" "$dest/share/julia"
    "$wasi_python" "$wasi_share/wasm-split-data.py" --chunk-size single "$work/module.wasm" "$dest/bin/julia.wasm"
    cp -R "$prefix/etc" "$dest/"
    cp -R "$(dirname "$wasi_host")" "$dest/share/"
    for path in "$data"/*; do
        [[ $path == "$wasi_share" ]] || cp -R "$path" "$dest/share/julia/"
    done
    cp -R "$depot/." "$dest/share/julia/"
    sed '/^self=/a\
: "${JULIA_PROJECT:=$dir/../share/julia/environments/image}"\
: "${WASM_HOST_OPTIONS:=--dir=/ --dir=$dir/../share/julia::/depot --host-env --allow-processes}"\
export JULIA_PROJECT' "$wasi_share/launcher.sh" >"$dest/bin/julia"
    chmod +x "$dest/bin/julia"
    JULIA_PROJECT="$dest/share/julia/environments/image" JULIA_DEPOT_PATH="$work/verify:" \
        JULIA_LOAD_PATH=@:@stdlib NODE="$node" "$dest/bin/julia" --startup-file=no --compile=min -e '
        for (name, uuid) in Base.parsed_toml(Base.active_project())["deps"]
            id = Base.PkgId(Base.UUID(uuid), name)
            Base.in_sysimage(id) || error("package missing from image: ", name)
        end
        llvm = ccall(:jl_get_LLVM_VERSION, UInt32, ())
        (llvm != 0) == (ARGS[1] == "yes") || error("unexpected compiler setting")
        println("Verified resident project dependencies, LLVM=", llvm)' "$2"
    if (( browser )); then
        mkdir "$dest/browser"
        ln "$dest"/bin/julia.wasm* "$dest/browser/"
        cp "$dest"/share/wasi-host/*.mjs "$dest/browser/"
        tar --format=gnu --owner=0 --group=0 -cf "$dest/browser/julia-share.tar" -C "$dest" share/julia
    fi
}
if [[ $compiler == both ]]; then
    install_image "$out/lean" no
    install_image "$out/compiler" yes
else
    install_image "$out" "$compiler"
fi
