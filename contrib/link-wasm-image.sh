#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 5 || ( $3 != wasm32 && $3 != wasm64 ) ]]; then
    printf 'usage: %s JULIA-IMAGE WASM-LD {wasm32|wasm64} MANIFEST OUTPUT.o\n' "$0" >&2
    exit 2
fi
emitter=$1
linker=$2
arch=$3
manifest=$4
output=$5

members=$("$emitter" verify "$manifest")
directory=$(cd -- "$(dirname -- "$manifest")" && pwd)
objects=()
while IFS= read -r member; do
    objects+=("$directory/$member")
done <<< "$members"
"$linker" -m "$arch" -r --fatal-warnings -o "$output" "${objects[@]}"
