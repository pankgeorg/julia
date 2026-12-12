#!/bin/sh
# This file is a part of Julia. License is MIT: https://julialang.org/license

exec python3 -B "$(dirname "$0")/smoke.py" "$@"
