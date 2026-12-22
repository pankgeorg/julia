#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
#
# Links a WASI command from an emitted image (julia-image emit's manifest and members),
# the installed runtime and its libraries, as the build directory links julia.wasm
# (cli/wasm.mk): it verifies and relocates the image, generates the foreign-call
# adapters, links a probe, describes its libraries and links the module.
#
# usage: wasi-link [--work DIR] [--no-entry] -o OUTPUT.wasm MANIFEST [OBJECT|FLAG...]
#
# OBJECTs come before the image. Unless --no-entry is given, the installed command
# entry, whose main calls the image's julia_app_main, is the first of them. Arguments
# that start with - are compiler driver flags for both links.
set -euo pipefail

prefix=$(cd -- "$(dirname -- "$0")/@PREFIX_FROM_SCRIPT@" && pwd)
# shellcheck source=/dev/null
. "$prefix/@RECIPE@"

usage() { printf 'usage: %s [--work DIR] [--no-entry] -o OUTPUT.wasm MANIFEST [OBJECT|FLAG...]\n' "$0" >&2; exit 2; }
work= output= entry=1
while [[ $# -gt 0 ]]; do
    case $1 in
        --work) work=$2; shift 2 ;;
        --no-entry) entry=0; shift ;;
        -o) output=$2; shift 2 ;;
        --) shift; break ;;
        -*) usage ;;
        *) break ;;
    esac
done
[[ -n $output && $# -ge 1 ]] || usage
for side in "${wasi_sides[@]}"; do
    if [[ ${output##*/} == "$side.wasm" ]]; then
        echo "$output is reserved for a startup library." >&2
        exit 2
    fi
done
manifest=$1; shift
objects=() flags=()
[[ $entry == 1 ]] && objects+=("$wasi_entry")
for arg in "$@"; do
    case $arg in -*) flags+=("$arg") ;; *) objects+=("$arg") ;; esac
done
if [[ -z $work ]]; then
    work=$(mktemp -d)
    trap 'rm -rf -- "$work"' EXIT
fi
mkdir -p -- "$work"
ffi=$wasi_share/ffi
libraries=(julia libc "${wasi_c_packages[@]}")
llvm_ir=()
if (( ${#wasi_llvm[@]} )); then
    libraries+=(LLVM)
    llvm_ir=("$wasi_lib"/libLLVM{Core,IRReader,Analysis,BitReader,BitWriter}.a)
fi

"$wasi_share/link-wasm-image.sh" "$wasi_emitter" "$wasi_ld" "$wasi_arch" \
    "$wasi_share/runtime-layout.txt" "$manifest" "$work/image.o"

inputs=("${objects[@]}" "$work/image.o" -Wl,--whole-archive "${wasi_runtime[@]}" -Wl,--no-whole-archive
        "${wasi_archives[@]}" "${wasi_llvm[@]}" "${wasi_libs[@]}")
link=("${wasi_cxx[@]}" "${wasi_ldflags[@]}" "${flags[@]}" "-Wl,@$ffi/roots.rsp" "${inputs[@]}" "$work/adapters.o")

"$wasi_node" "$wasi_share/wasm-ffi-adapters.mjs" "${objects[@]}" "$work/image.o" \
    "${wasi_runtime[@]}" "${wasi_archives[@]}" "${llvm_ir[@]}" "${wasi_c_sdk_archives[@]}" > "$work/adapters.c"
"${wasi_cc[@]}" "${wasi_generator_flags[@]}" -fno-builtin -c "$work/adapters.c" -o "$work/adapters.o"
probe=()
if (( ${#wasi_sides[@]} )); then
    probe=("-Wl,@$wasi_share/wasi-library-exports.rsp")
fi
"${link[@]}" "${probe[@]}" -Wl,--no-gc-sections,--emit-relocs,--strip-debug -o "$work/probe.wasm"

aliases() {
    case $1 in
        julia) printf 'libjulia-internal,libjulia' ;;
        libc) printf 'libc,liblibc' ;;
        *) printf 'lib%s' "$1" ;;
    esac
}
describe=()
for side in "${wasi_sides[@]}"; do
    describe+=(--side "$side")
done
describe+=(--library-data "$(aliases julia)" "$ffi/julia.data")
for l in libc "${wasi_c_packages[@]}"; do
    describe+=(--library-data "$(aliases "$l")" "$ffi/$l.data")
done
declarations=()
for l in "${libraries[@]}"; do
    describe+=(--library "$(aliases "$l")" "$ffi/$l.functions")
    declarations+=("$ffi/$l.decl")
done
"$wasi_python" "$wasi_share/wasm-ffi-libraries.py" descriptor "$work/probe.wasm" --roots "$ffi/roots.rsp" \
    "${describe[@]}" --declarations "${declarations[@]}" > "$work/libraries.c"
"${wasi_cc[@]}" "${wasi_generator_flags[@]}" -fno-builtin -c "$work/libraries.c" -o "$work/libraries.o"

if (( ${#wasi_sides[@]} )); then
    final=()
    for arg in "${link[@]}"; do
        [[ $arg == "-Wl,@$ffi/roots.rsp" ]] && continue
        for side in "${wasi_sides[@]}"; do
            [[ $arg == "$wasi_lib/$side.a" ]] && continue 2
        done
        final+=("$arg")
    done
    link=("${final[@]}" "-Wl,@$wasi_share/wasi-library-exports.rsp,--export-table,--growable-table,--export=__c_longjmp")
fi
"${link[@]}" "$work/libraries.o" -o "$work/module.wasm"
audited=()
for f in "${wasi_runtime[@]}" "${wasi_archives[@]}"; do
    case ${f##*/} in libtarget_parsing.a) ;; *) audited+=("--audited=$f") ;; esac
done
"$wasi_python" "$wasi_share/check-wasm-locals.py" --nm="$wasi_nm" --julia="$work/image.o" \
    "${audited[@]}" "$work/module.wasm"
if (( ${#wasi_sides[@]} )); then
    (
        dir=$(dirname -- "$output")
        stage=$(mktemp -d "$dir/.wasi-link.XXXXXX")
        trap 'rm -rf -- "$stage"' EXIT
        for side in "${wasi_sides[@]}"; do
            src=$wasi_bin/$side.wasm dest=$dir/$side.wasm
            if [[ ! -e $dest ]]; then
                cp "$src" "$stage/$side.wasm"
                ln "$stage/$side.wasm" "$dest" 2>/dev/null || [[ -e $dest ]]
            fi
            cmp -s "$src" "$dest" || {
                echo "$dest differs from the installed library. Use a separate output directory." >&2
                exit 1
            }
        done
        spec=$dir/wasi-libraries
        if [[ $(basename -- "$dir") == bin ]]; then
            spec=$dir/../share/wasi-libraries
        fi
        if [[ ! -e $spec ]]; then
            mkdir -p "$(dirname -- "$spec")"
            cp -R "$wasi_spec" "$stage/wasi-libraries"
            mv -T "$stage/wasi-libraries" "$spec" 2>/dev/null || [[ -d $spec ]]
        fi
        if [[ ! $spec -ef $wasi_spec ]] && ! diff -qr "$spec" "$wasi_spec"; then
            echo "Different replacement kit at $spec. Use a separate output directory." >&2
            exit 1
        fi
    )
fi
mv -f -- "$work/module.wasm" "$output"
