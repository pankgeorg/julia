#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

# Package cache files without native code (--pkgimages=no) on the compiler command: a
# precompile child process writes the cache files of three fixture packages (a dependency,
# an __init__, a generated function and an extension), later processes load them, and an
# edit makes them stale.
#   check-jit-precompile.sh COMPILER_PREFIX [LEAN_PREFIX]
# A prefix holds bin/julia, as check-jit-repl.sh installs it (WASI_JIT_OUTPUT/compiler-64).
# Environment: WASI_JIT_OUTPUT, the output directory (default: a temporary directory).
set -euo pipefail

if [[ $# -lt 1 ]]; then
    echo "usage: $0 COMPILER_PREFIX [LEAN_PREFIX]" >&2
    exit 2
fi
here=$(cd "$(dirname "$0")" && pwd)
compiler=$(realpath "$1")
lean=${2:+$(realpath "$2")}
out=$(realpath -m "${WASI_JIT_OUTPUT:-$(mktemp -d)}")
rm -rf "$out/pkgs" "$out/env" "$out/depot"
mkdir -p "$out/env" "$out/depot"
cp -r "$here/packages" "$out/pkgs"
cat > "$out/env/Project.toml" <<TOML
[deps]
PCMid = "2df62d77-a582-4ff8-a052-66fedd0a76cb"
PCWeak = "fc32336f-ac00-4572-b41f-11f295e8c362"
TOML
cat > "$out/env/Manifest.toml" <<TOML
manifest_format = "2.0"

[[deps.PCLeaf]]
path = "$out/pkgs/PCLeaf"
uuid = "c35602ea-71de-4f12-9978-bb6b11c3406e"
version = "0.1.0"

[[deps.PCMid]]
deps = ["PCLeaf"]
path = "$out/pkgs/PCMid"
uuid = "2df62d77-a582-4ff8-a052-66fedd0a76cb"
version = "0.1.0"
weakdeps = ["PCWeak"]

    [deps.PCMid.extensions]
    PCMidWeakExt = "PCWeak"

[[deps.PCWeak]]
path = "$out/pkgs/PCWeak"
uuid = "fc32336f-ac00-4572-b41f-11f295e8c362"
version = "0.1.0"
TOML
export JULIA_DEPOT_PATH=$out/depot:
fail=0

run() { # run NAME PREFIX OPTIONS...: the probe in a fresh process; output in $out/NAME.log
    local name=$1 prefix=$2 start end status=0
    shift 2
    start=$(date +%s.%N)
    "$prefix/bin/julia" --startup-file=no --history-file=no --project="$out/env" "$@" \
        "$here/probe.jl" "$here/../guest-jit-repl/jitstats.jl" > "$out/$name.log" 2>&1 || status=$?
    end=$(date +%s.%N)
    printf '%s wall_s=%.3f status=%d\n' "$name" "$(echo "$end - $start" | bc)" "$status"
    grep -E '^(LOAD|BEFORE|CALL|TOTAL|STATS|TAG|SELFTEST|probe:)' "$out/$name.log" | sed 's/^/  /' || true
    [[ $status == 0 ]] || { echo "  $name: FAIL (status $status, $out/$name.log)"; fail=1; }
}
expect() { # expect NAME PATTERN: NAME's log has a line matching PATTERN
    if grep -Eq "$2" "$out/$1.log"; then echo "  $1: pass ($2)"; else echo "  $1: FAIL (no line matching '$2')"; fail=1; fi
}
reject() { # reject NAME PATTERN: NAME's log has no line matching PATTERN
    if grep -Eq "$2" "$out/$1.log"; then echo "  $1: FAIL (a line matches '$2')"; fail=1; else echo "  $1: pass (no '$2')"; fi
}
origins() { # origins NAME LEAF MID WEAK EXT: c when the module came from its cache file, s from source
    local name=$1 m
    shift
    for m in PCLeaf PCMid PCWeak PCMidWeakExt; do
        if [[ $1 == c ]]; then expect "$name" "^ORIGIN $m cache=.*/compiled/"; else expect "$name" "^ORIGIN $m cache=none$"; fi
        shift
    done
}
no_ji=(--pkgimages=no)
before='^TOTAL 333833506$'   # sumsq(1000) + tuplesum((1, 2, 3)) with BIAS = 0
after='^TOTAL 333834506$'    # and with BIAS = 1: one more per term
compiled='how_sumsq_first=compiled'  # sumsq has a loop, so its first call compiles it

run source "$compiler" --compiled-modules=no
origins source s s s s
expect source "$before"
expect source "$compiled"
expect source '^SELFTEST reusable: pass$'
[[ -n $lean ]] && { run source-lean "$lean" --compiled-modules=no; origins source-lean s s s s; expect source-lean "$before"; }

run precompile "$compiler" --compiled-modules=yes "${no_ji[@]}"
origins precompile c c c c
ls -l "$out"/depot/compiled/*/*/ > "$out/cache-files.txt" 2>&1 || true
jis=$(find "$out/depot" -name '*.ji')
echo "  cache files: $(echo -n "$jis" | grep -c .), $(du -cb $jis /dev/null | tail -1 | cut -f1) bytes"

run cached "$compiler" --compiled-modules=existing "${no_ji[@]}"
origins cached c c c c
expect cached 'BEFORE sumsq=inferred total=inferred tuplesum=inferred'
expect cached "$before"
expect cached "$compiled"
reject cached '^Precompiling'
if [[ -n $lean ]]; then
    run cached-lean "$lean" --compiled-modules=existing "${no_ji[@]}"
    origins cached-lean c c c c
    expect cached-lean "$before"
fi

# An edit to the leaf makes its cache file and those of its dependents stale; PCWeak does not
# depend on it.
sed -i 's/"leaf-1"/"leaf-2"/; s/^const BIAS = 0$/const BIAS = 1/' "$out/pkgs/PCLeaf/src/PCLeaf.jl"
grep -q '^const BIAS = 1$' "$out/pkgs/PCLeaf/src/PCLeaf.jl" || { echo "  stale: FAIL (the edit did not apply)"; fail=1; }
run stale "$compiler" --compiled-modules=existing "${no_ji[@]}"
origins stale s s c s
expect stale 'TAG leaf-2'
expect stale "$after"
run recompile "$compiler" --compiled-modules=yes "${no_ji[@]}"
origins recompile c c c c
expect recompile "$after"
run recached "$compiler" --compiled-modules=existing "${no_ji[@]}"
origins recached c c c c
expect recached 'TAG leaf-2'
expect recached "$after"
expect recached "$compiled"
reject recached '^Precompiling'

[[ $fail == 0 ]] && echo "check-jit-precompile: pass" || echo "check-jit-precompile: FAIL"
exit $fail
