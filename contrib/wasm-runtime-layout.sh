#!/usr/bin/env bash
set -euo pipefail

if [[ $# -lt 5 || $# -gt 6 || ( $4 != wasm32 && $4 != wasm64 ) ]]; then
    printf 'usage: %s LLVM-AR WASM-LD NODE {wasm32|wasm64} LIBJULIA-INTERNAL.a [release|debug]\n' "$0" >&2
    exit 2
fi

mode=${6:-release}
case $mode in
    release) member=runtime-layout.static.o ;;
    debug) member=runtime-layout.static.dbg.obj ;;
    *) printf 'invalid build mode: %s\n' "$6" >&2; exit 2 ;;
esac

probe=$(mktemp -d)
trap 'rm -rf -- "$probe"' EXIT

flags=()
if [[ $mode == debug ]]; then
    printf '%s\n' __assert_fail > "$probe/undefined"
    flags+=(--allow-undefined-file="$probe/undefined")
fi

"$1" p "$5" "$member" > "$probe/layout.o"
"$2" -m "$4" --no-entry --export=jl_runtime_layout_fingerprint "${flags[@]}" -o "$probe/layout.wasm" "$probe/layout.o"
"$3" -e '
const fs = require("node:fs");
const probe = new WebAssembly.Module(fs.readFileSync(process.argv[1]));
const env = { __assert_fail() { throw new Error("runtime layout assertion failed"); } };
const {jl_runtime_layout_fingerprint} = new WebAssembly.Instance(probe, { env }).exports;
console.log(BigInt.asUintN(64, jl_runtime_layout_fingerprint()).toString(16).padStart(16, "0"));
' "$probe/layout.wasm"
