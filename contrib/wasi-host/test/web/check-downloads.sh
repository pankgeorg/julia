#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
#
# BROWSER, NODE, INSTALL and WORK point to a browser executable, Node 24,
# the installed WASI Julia prefix and the fixture's scratch directory.
# WASM_MODULE optionally selects a command separate from its installed data.
# DOWNLOADS_IMAGE=legacy explicitly skips images that predate browser Fetch.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
if [[ -z ${BROWSER:-} ]] || ! command -v "$BROWSER" >/dev/null; then
    echo 'SKIP: browser executable unavailable'
    exit 0
fi
case ${DOWNLOADS_IMAGE:-current} in
    legacy) echo 'SKIP: legacy image does not support browser Downloads'; exit 0 ;;
    current) ;;
    *) echo 'DOWNLOADS_IMAGE must be current or legacy' >&2; exit 1 ;;
esac
: "$NODE" "$INSTALL" "$WORK"
WASM_MODULE=${WASM_MODULE:-$INSTALL/bin/julia.wasm}
if [[ ! -r $WASM_MODULE ]]; then
    printf 'Missing current WASI command: %s\n' "$WASM_MODULE" >&2
    exit 1
fi
mkdir -p "$WORK"
WORK=$(realpath "$WORK")
export TMPDIR=$WORK
export WEB_PKG_FIXTURE=$WORK/server

export http_proxy=http://127.0.0.1:9 https_proxy=http://127.0.0.1:9
export all_proxy=http://127.0.0.1:9 ftp_proxy=http://127.0.0.1:9
export HTTP_PROXY=$http_proxy HTTPS_PROXY=$https_proxy ALL_PROXY=$all_proxy FTP_PROXY=$ftp_proxy
export no_proxy=localhost,127.0.0.1 NO_PROXY=localhost,127.0.0.1

casefile=$WORK/downloads.json
bundle=$WORK/downloads-share.tar
profile=$(mktemp -d "$WORK/profile.XXXXXXXX")
trap 'rm -rf "$profile" "$profile.browser.log"; rm -f "$bundle"' EXIT

python3 "$here/pkg-fixture.py" "$WEB_PKG_FIXTURE"
tar --dereference --format=gnu --owner=0 --group=0 -cf "$bundle" -C "$INSTALL" share/julia
python3 - "$casefile" <<'PY'
import json
import os
import sys
from pathlib import Path

config = {
    "module": "/julia.wasm",
    "args": ["/bin/julia", "--startup-file=no", "--compiled-modules=existing", "/downloads.jl", "{origin}", "pkg"],
    "env": {
        "HOME": "/home", "JULIA_DEPOT_PATH": "/home/depot:",
        "JULIA_PKG_SERVER": "{origin}/fixture", "JULIA_PKG_OFFLINE": "false",
        "http_proxy": os.environ["http_proxy"], "https_proxy": os.environ["https_proxy"],
        "all_proxy": os.environ["all_proxy"], "no_proxy": os.environ["no_proxy"],
    },
    "downloadProxy": {"https://example.invalid": "/fixture"},
    "bundles": [{"url": "/share.tar", "at": "/"}],
    "dirs": ["/home/depot", "/tmp"],
    "files": [
        {"path": "/downloads.jl", "url": "/h/test/web/downloads.jl"},
        {"path": "/pkg-downloads.jl", "url": "/h/test/web/pkg-downloads.jl"},
    ],
}
Path(sys.argv[1]).write_text(json.dumps({"config": config, "steps": [{"exit": 0, "timeout": 180}]}))
PY

flags=()
if [[ $(basename "$BROWSER") != *firefox* ]]; then
    flags+=(--browser-flag=--proxy-server=http://127.0.0.1:9 --browser-flag=--disable-quic)
fi
"$NODE" "$here/serve.mjs" --browser="$BROWSER" --profile="$profile" --keep-profile \
    --map=h="$here/../.." --file=/julia.wasm="$WASM_MODULE" \
    --file=/share.tar="$bundle" --file=/case.json="$casefile" \
    --handler="$here/downloads-server.mjs" --timeout=210 \
    --query='case=/case.json&where=page' "${flags[@]}" /h/test/web/downloads.html
