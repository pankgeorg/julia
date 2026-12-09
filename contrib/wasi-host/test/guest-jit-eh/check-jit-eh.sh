#!/usr/bin/env bash
# Exceptions, unwinding and backtraces through code compiled at run time, and failures of
# the compiler: the eh modes of the worlds fixture, on its small image with compiled code.
# The environment is check-jit-worlds.sh's, including its image-mode variables.
set -euo pipefail
if [[ $# -lt 1 || ( $1 != 64 && $1 != 32 ) ]]; then
    echo "usage: $0 32|64 [mode...]" >&2
    exit 2
fi
width=$1
shift
modes=("$@")
if [[ ${#modes[@]} == 0 ]]; then modes=(eh eh-interrupt eh-force eh-compiler eh-fatal eh-overrun eh-stack-deep); fi
here=$(cd "$(dirname "$0")" && pwd)
exec "$here/../guest-jit-worlds/check-jit-worlds.sh" "$width" "${modes[@]}"
