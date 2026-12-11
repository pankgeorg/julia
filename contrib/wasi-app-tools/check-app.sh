#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
#
# Builds the trimmed program hello.jl with an installation's application tools only
# (julia-wasi-config, its producer, emitter and link driver), then runs it and checks its
# arguments, output, exit status, exit hook and uncaught exception.
#
# usage: check-app.sh PREFIX WORKDIR
set -euo pipefail
fail() { printf 'check-wasm-app-tools: %s\n' "$*" >&2; exit 1; }
[[ $# == 2 ]] || { printf 'usage: %s PREFIX WORKDIR\n' "$0" >&2; exit 2; }
config=$1/bin/julia-wasi-config
work=$2
here=$(cd -- "$(dirname -- "$0")" && pwd)
[[ -x $config ]] || fail "$config is missing; run make install-wasm-app-tools with the same prefix"
ask() {
    local out
    out=$("$config" "$2") || fail "$config $2 failed"
    mapfile -t "$1" <<< "$out"
}
ask producer --producer
ask flags --producer-args
ask emit --emit
ask run --run
ask emitter --emitter
ask layout --runtime-layout
ask link --link
rm -rf -- "$work"
mkdir -p -- "$work"

"${producer[@]}" "--env=JULIA_DEPOT_PATH=$work/depot" --env=JULIA_LOAD_PATH=@stdlib "${flags[@]}" \
    --experimental --trim=safe --strip-ir --strip-metadata --output-incremental=no \
    --output-unopt-bc "$work/hello.a" --output-ji "$work/hello.ji" "$here/hello.jl"
"${emitter[0]}" emit --runtime-layout "${layout[0]}" --heap "$work/hello.ji" "${emit[@]}" \
    "$work/hello.a" "$work/emitted" object
"${link[0]}" --work "$work/link" -o "$work/hello.wasm" "$work/emitted/manifest.json"

# expect STATUS STDOUT STDERR-PATTERN ARGUMENT...; an empty pattern checks nothing on stderr.
expect() {
    local status=$1 stdout=$2 stderr=$3 rc=0
    shift 3
    "${run[@]}" "$work/hello.wasm" "$@" > "$work/out" 2> "$work/err" || rc=$?
    printf '$ hello.wasm%s\n' "$(printf ' %q' "$@")"
    cat -- "$work/out" "$work/err"
    printf '(exit %d)\n' "$rc"
    [[ $rc == "$status" ]] || fail "exit status $rc, expected $status"
    [[ $(cat -- "$work/out") == "$stdout" ]] || fail "unexpected output"
    [[ -z $stderr ]] || grep -q -- "$stderr" "$work/err" || fail "no '$stderr' on stderr"
}
expect 0 $'Hello from a trimmed app, check|two words\nexit hook, status 0' '' check 'two words'
expect 7 'exit hook, status 7' '' status 7
expect 1 'exit hook, status 1' 'the program threw' throw
