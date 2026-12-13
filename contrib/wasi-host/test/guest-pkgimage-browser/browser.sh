#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
profile=$(mktemp -d)
trap 'rm -rf "$profile"' EXIT
export HOME=$profile XDG_RUNTIME_DIR=$profile
for group in workers page fallback; do
    "$NODE" "$here/../web/serve.mjs" --browser="$BROWSER" --profile="$profile/$group" --isolate \
        --map=h="$here/../.." --map=assets=public --file=/jit.wasm="$1/bin/julia.wasm" \
        --file=/lean.wasm="$2/bin/julia.wasm" --query="$group" /h/test/guest-pkgimage-browser/check.html
done
