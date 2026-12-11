#!/bin/sh
# This file is a part of Julia. License is MIT: https://julialang.org/license
#
# Runs a WebAssembly module under Node as if it were this command: installed
# (copied or linked) as DIR/NAME, it runs DIR/NAME.wasm with the caller's
# arguments, and the module's argv[0] (and so uv_exepath) is this command's
# absolute path, so starting argv[0] starts the module again.
#
# Environment:
#   WASM_MODULE        the module (default: DIR/NAME.wasm)
#   WASM_HOST          the loader, run.mjs (default: DIR/run.mjs, then
#                      DIR/../share/wasi-host/run.mjs, then the run.mjs beside
#                      this script's own file)
#   WASM_HOST_OPTIONS  options for the loader, such as --dir=HOST::GUEST,
#                      split at whitespace, without filename expansion (an
#                      option cannot contain whitespace)
#   NODE               Node 24 or later (default: node)
#   HOME               the module's home directory (default: the user's home
#                      directory in the password database, as for a native
#                      program)
#
# Symbolic links to this script are followed with `ls -ld` (POSIX has no
# readlink); a link whose name or target contains " -> " is not.

run_node() {
  node=$1
  shift
  exec "$node" --stack-size="$stack" --wasm-stack-switching-stack-size="$stack" "$@"
}

# Leave room on the main thread stack for frames outside V8's budget.
stack=20480
limit=$(ulimit -S -s 2>/dev/null) || limit=
case $limit in
  unlimited) ;;
  ''|*[!0-9]*)
    echo "${0##*/}: cannot determine the host stack limit for Node" >&2
    exit 1 ;;
  *)
    if [ "$limit" -lt 24576 ] && ! ulimit -S -s 24576 2>/dev/null; then
      if [ "$limit" -lt 2048 ]; then
        echo "${0##*/}: host stack limit is $limit KiB; Node requires at least 2048 KiB" >&2
        exit 1
      fi
      stack=$((limit - 1024))
      if [ "$stack" -gt 20480 ]; then stack=20480; fi
    fi ;;
esac

# The source launcher also runs the loader directly for image builds and checks.
case ${0##*/}:${1:-} in
  launcher.sh:--node) shift; run_node "$@" ;;
esac

dir=$(cd -- "$(dirname -- "$0")" && pwd -P) || exit 127
name=$(basename -- "$0")
self="$dir/$name"
module=${WASM_MODULE:-"$self.wasm"}

host=${WASM_HOST:-}
if [ -z "$host" ]; then
  if [ -f "$dir/run.mjs" ]; then
    host="$dir/run.mjs"
  elif [ -f "$dir/../share/wasi-host/run.mjs" ]; then
    host="$dir/../share/wasi-host/run.mjs"
  else
    f=$0
    n=0
    while [ -L "$f" ] && [ "$n" -lt 40 ]; do
      link=$(ls -ld -- "$f") || break
      target=${link#*" -> "}
      case $target in
        /*) f=$target ;;
        *) f=$(dirname -- "$f")/$target ;;
      esac
      n=$((n + 1))
    done
    host="$(cd -- "$(dirname -- "$f")" && pwd -P)/run.mjs"
  fi
fi
if [ ! -f "$module" ]; then
  echo "$name: no module $module" >&2
  exit 127
fi
if [ -z "$host" ] || [ ! -f "$host" ]; then
  echo "$name: no loader (run.mjs) found; set WASM_HOST" >&2
  exit 127
fi

if [ -z "${HOME:-}" ] && command -v getent > /dev/null 2>&1; then
  HOME=$(getent passwd "$(id -u)" | cut -d: -f6)
  if [ -n "$HOME" ]; then export HOME; else unset HOME; fi
fi

set -f
# shellcheck disable=SC2086
run_node "${NODE:-node}" "$host" $WASM_HOST_OPTIONS --argv0="$self" -- "$module" "$@"
