#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
cfg=${LLVM_CONFIG:-llvm-config}
bin=$("$cfg" --bindir)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
"${CXX:-g++}" $("$cfg" --cxxflags) -I"$here/../../../../src" "$here/driver.cpp" \
    $("$cfg" --ldflags --libs core irreader transformutils --system-libs) \
    -Wl,-rpath,"$("$cfg" --libdir)" -o "$out/driver"

for width in 32 64; do
    for input in "$here"/*.ll; do
        echo "wasm$width ${input##*/}"
        { echo "target triple = \"wasm$width-unknown-wasip1\""; cat "$input"; } |
            "$out/driver" > "$out/lowered.ll"
        "${FILECHECK:-$bin/FileCheck}" "$input" < "$out/lowered.ll"
        "$bin/llc" -O0 -mattr=+tail-call "$out/lowered.ll" -o "$out/lowered.s"
        "${FILECHECK:-$bin/FileCheck}" --check-prefix=ASM "$input" < "$out/lowered.s"
    done
done
