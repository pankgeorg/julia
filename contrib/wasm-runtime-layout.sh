#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 5 || ( $4 != wasm32 && $4 != wasm64 ) ]]; then
    printf 'usage: %s LLVM-AR WASM-LD NODE {wasm32|wasm64} LIBJULIA-INTERNAL.a\n' "$0" >&2
    exit 2
fi

probe=$(mktemp -d)
trap 'rm -rf -- "$probe"' EXIT

"$1" p "$5" runtime-layout.static.o > "$probe/layout.o"
"$2" -m "$4" --no-entry --export=jl_runtime_layout_fingerprint -o "$probe/layout.wasm" "$probe/layout.o"
"$3" -e '
const fs = require("node:fs");
const probe = new WebAssembly.Module(fs.readFileSync(process.argv[1]));
const {jl_runtime_layout_fingerprint} = new WebAssembly.Instance(probe).exports;
console.log(BigInt.asUintN(64, jl_runtime_layout_fingerprint()).toString(16).padStart(16, "0"));
' "$probe/layout.wasm"
