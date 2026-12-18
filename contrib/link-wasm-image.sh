#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 6 || ( $3 != wasm32 && $3 != wasm64 ) ]]; then
    printf 'usage: %s JULIA-IMAGE WASM-LD {wasm32|wasm64} RUNTIME-LAYOUT MANIFEST OUTPUT.o\n' "$0" >&2
    exit 2
fi
emitter=$1
linker=$2
arch=$3
layout=$4
manifest=$5
output=$6

members=$("$emitter" verify "$manifest" "$arch" "$layout")
directory=$(cd -- "$(dirname -- "$manifest")" && pwd)
objects=()
while IFS= read -r member; do
    objects+=("$directory/$member")
done <<< "$members"
temporary=$(mktemp -d -- "$output.tmp.XXXXXX")
trap 'rm -rf -- "$temporary"' EXIT
candidate="$temporary/${output##*/}"
"$linker" -m "$arch" -r --fatal-warnings -o "$candidate" "${objects[@]}"
mv -f -- "$candidate" "$output"
