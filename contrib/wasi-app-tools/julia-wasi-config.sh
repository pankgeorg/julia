#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
#
# Prints how to build WASI programs with this installation, for the target it was built
# for; nothing about the host's libraries is inspected. Every option prints one argument
# per line, so that paths keep their boundaries.
#
#   --triple            the target triple
#   --cc                the target C compiler with its target flags
#   --cflags            flags for compiling C that includes julia.h
#   --ldflags --ldlibs  flags and inputs for linking a module with the runtime directly;
#                       a module also needs the foreign-call tables that --link adds
#   --link              the link driver: wasi-link [--work DIR] [--no-entry] -o OUT MANIFEST [OBJECT...]
#   --entry             the command entry object, whose main calls julia_app_main
#   --producer          the host command for the build-only producer; host options
#                       (run.mjs's, such as --env=NAME=VALUE) may follow it
#   --producer-args     the producer module, -J naming the module itself (its heap is linked
#                       in) and the Julia options matching --emit; Julia's further options
#                       and a program follow them
#   --emitter           the host julia-image
#   --emit              the arguments of julia-image emit after the archive: triple, CPU,
#                       features, optimization and debug levels
#   --runtime-layout    the runtime layout file for julia-image emit and verify
#   --run               the command that runs a module; the module and its arguments follow it
set -euo pipefail

prefix=$(cd -- "$(dirname -- "$0")/@PREFIX_FROM_SCRIPT@" && pwd)
# shellcheck source=/dev/null
. "$prefix/@RECIPE@"

node_options=(--stack-size=16384 --wasm-stack-switching-stack-size=16384)
[[ $# -gt 0 ]] || { sed -n '4,24s/^# \{0,1\}//p' "$0"; exit 2; }
for option in "$@"; do
    case $option in
        --triple) printf '%s\n' "$wasi_triple" ;;
        --cflags) printf '%s\n' "${wasi_cc[@]:1}" "-I$wasi_includedir" -DJL_LIBRARY_STATIC ;;
        --ldflags) printf '%s\n' "${wasi_cxx[@]:1}" "${wasi_ldflags[@]}" ;;
        --ldlibs) printf '%s\n' -Wl,--whole-archive "${wasi_runtime[@]}" -Wl,--no-whole-archive \
            "${wasi_archives[@]}" "${wasi_libs[@]}" ;;
        --cc) printf '%s\n' "${wasi_cc[@]}" ;;
        --link) printf '%s\n' "$prefix/@LIBEXEC_JULIA@/wasi-link" ;;
        --entry) printf '%s\n' "$wasi_entry" ;;
        --producer) printf '%s\n' "$wasi_node" "${node_options[@]}" "$wasi_host" --dir=/ \
            --env=JULIA_NUM_THREADS=1 "--argv0=$wasi_julia" ;;
        --producer-args) printf '%s\n' "$wasi_producer" -J "$wasi_producer" --startup-file=no \
            --history-file=no --compile=min "-Cnative,$wasi_features" -O1 -g1 --compress-sysimage=no ;;
        --emitter) printf '%s\n' "$wasi_emitter" ;;
        --emit) printf '%s\n' "$wasi_triple" generic "$wasi_features" "$wasi_optlevel" 0 ;;
        --runtime-layout) printf '%s\n' "$wasi_share/runtime-layout.txt" ;;
        --run) printf '%s\n' "$wasi_node" "${node_options[@]}" "$wasi_host" ;;
        *) printf 'julia-wasi-config: unknown option %s\n' "$option" >&2; exit 2 ;;
    esac
done
