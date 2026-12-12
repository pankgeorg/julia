#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

set -euo pipefail
exe=$(realpath "${1:?pass a monolithic prefix}")/bin/julia
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
export WASM_MODULE=$work/invalid.wasm
python3 - "$exe.wasm" "$WASM_MODULE" <<'PY'
import mmap
import shutil
import sys

shutil.copyfile(sys.argv[1], sys.argv[2])
with open(sys.argv[2], "r+b") as f, mmap.mmap(f.fileno(), 0) as data:
    prefix = b"\xfbjli\r\n\x1a\n\x12\x00\xff\xfe"
    at = data.find(prefix)
    assert at > 0 and data.find(prefix, at + 1) == -1
    at += len(prefix)
    assert data[at] in (4, 8)
    at += 1
    for _ in range(4):  # uname, architecture, version, GC ABI
        at = data.find(b"\0", at) + 1
        assert at
    assert data[at] in (0, 2)
    data[at] |= 1
PY
if "$exe" --startup-file=no -e 'println(2)' > "$work/log" 2>&1; then
    echo 'accepted package header in a system image' >&2
    exit 1
fi
head -4 "$work/log"
grep -q 'Julia image heap cannot be restored: it is not a system image heap' "$work/log"
