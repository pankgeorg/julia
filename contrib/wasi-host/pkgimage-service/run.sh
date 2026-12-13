#!/bin/sh
# This file is a part of Julia. License is MIT: https://julialang.org/license

set -eu
if [ "$#" -ne 7 ]; then
    printf '%s\n' 'usage: run.sh serve|publish PREFIX RELEASE WORKER_STORE OBJECT_STORE KEY PORT|REQUEST_FILE' >&2
    exit 2
fi
umask 077
mkdir -p -- "$4" "$5"
directory=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
exec flock -n -F "$5/.lock" flock -n -F "$4/.service-lock" "${NODE:-node}" "$directory/cli.mjs" "$@"
