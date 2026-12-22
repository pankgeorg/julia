#!/bin/bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
set -eu
ld=$1 arch=$2 archive=$3 output=$4
shift 4
"$ld" -m"$arch" --experimental-pic -shared -Bsymbolic --no-entry --allow-undefined \
    --fatal-warnings --export-all --export=__wasm_call_ctors "$@" --whole-archive "$archive" -o "$output"
