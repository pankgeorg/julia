#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

# The run-time compiler on a full image: links the compiler command (a runtime-codegen build)
# and, when given a build without codegen, the lean command from the same image object (make
# goal wasm-fixture-jit-repl), installs each as bin/julia with the standard libraries beside
# it, and runs the cases on them, each in fresh processes.
#   check-jit-repl.sh 32|64 [case...]
# Cases (default: all but latency):
#   commands   link both commands; sizes, and `-e 'println(1+1)'` on each
#   eval       define, call, redefine and call with -e; the compiler's code ran
#   script     script.jl under --compile=no, min, yes and all on the compiler command, and under
#              the default options on the lean one
#   boxed      template specialization, explicit entries, recursion and bounded observation
#   package    a pure-Julia package loaded from source from a depot (package.jl), on both
#   repl       the REPL on a pseudo-terminal (repl-pty.py), on both
#   latency    time to first prompt and output, first and warm calls, on both
# Environment:
#   WASI_JULIA_PRODUCER      IR-only build directory; its library image (julia-wasm-image) and
#                            staged standard libraries are the default image and libraries
#   WASI_JIT_IMAGE           relocated image object with Base, the standard libraries and REPL
#   WASI_JULIA_INPUTS        runtime-codegen build directory (WASM_RUNTIME_CODEGEN=1)
#   WASI_JULIA_LEAN_INPUTS   build directory without codegen (optional; lean cases need it)
#   WASI_JULIA_STDLIB        the standard libraries' source directory, stdlib/vX.Y (needed with
#                            WASI_JIT_IMAGE)
#   WASI_JIT_OUTPUT          output directory
#   WASI_JIT_DEPOT           a depot that holds MsgPack 1.3.1 (the package case needs it)
#   WASI_NODE                Node with JSPI; WASI_NODE_STACK_KIB its stacks (default 8192)
#   WASI_JIT_SCALE           multiplies the REPL's deadlines (default 1)
set -euo pipefail

if [[ $# -lt 1 || ( $1 != 64 && $1 != 32 ) ]]; then
    echo "usage: $0 32|64 [case...]" >&2
    exit 2
fi
width=$1
shift
cases=("$@")
[[ ${#cases[@]} == 0 ]] && cases=(commands eval script boxed package repl)
here=$(cd "$(dirname "$0")" && pwd)
host=$(cd "$here/../.." && pwd)
: "${WASI_JULIA_INPUTS:?Set WASI_JULIA_INPUTS to the runtime-codegen build directory}"
: "${WASI_JIT_OUTPUT:?Set WASI_JIT_OUTPUT to the output directory}"
. "$here/../guest-jit-image.sh"
jit_image_args 5
if [[ -z ${WASI_JULIA_STDLIB:-} && -n ${jit_producer_dir:-} ]]; then
    WASI_JULIA_STDLIB=$jit_producer_dir/usr/share/julia/stdlib/v$(jit_setting JULIA_MAJOR_VERSION).$(jit_setting JULIA_MINOR_VERSION)
fi
: "${WASI_JULIA_STDLIB:?Set WASI_JULIA_STDLIB to the standard libraries directory}"
node=$(command -v "${WASI_NODE:-node}")
out=$(realpath -m "$WASI_JIT_OUTPUT")
mkdir -p "$out"
fail=0

# Node with the stacks the commands are measured with: the launcher cannot pass node options.
kib=${WASI_NODE_STACK_KIB:-8192}
cat > "$out/node" <<EOF
#!/bin/sh
exec "$node" --stack-size=$kib --wasm-stack-switching-stack-size=$kib "\$@"
EOF
chmod +x "$out/node"
export NODE=$out/node WASM_HOST=$host/run.mjs

profiles=(compiler)
[[ -n ${WASI_JULIA_LEAN_INPUTS:-} ]] && profiles+=(lean)
inputs() { if [[ $1 == compiler ]]; then echo "$WASI_JULIA_INPUTS"; else echo "$WASI_JULIA_LEAN_INPUTS"; fi; }
prefix() { echo "$out/$1-$width"; }
julia() { local p; p=$(prefix "$1"); shift; "$p/bin/julia" --startup-file=no --history-file=no "$@"; }

link() {
    local p dir version
    p=$(prefix "$1")
    dir=$out/$1-wasm$width
    make -j4 -C "$(inputs "$1")/cli" wasm-fixture-jit-repl WASI_FIXTURE_ARCH="wasm$width" \
        WASI_FIXTURE_DIR="$dir" WASI_NODE="$node" "${jit_args[@]}"
    version=$(basename "$(realpath "$WASI_JULIA_STDLIB")")
    mkdir -p "$p/bin" "$p/share/julia/stdlib"
    cp "$host/launcher.sh" "$p/bin/julia"
    ln -sfn "$dir/jit-repl/julia.wasm" "$p/bin/julia.wasm"
    ln -sfn "$(realpath "$WASI_JULIA_STDLIB")" "$p/share/julia/stdlib/$version"
    printf '%s raw_bytes=%s gzip_bytes=%s\n' "$1-$width" "$(stat -L -c %s "$p/bin/julia.wasm")" \
        "$(gzip -n -6 -c "$p/bin/julia.wasm" | wc -c)"
}
for profile in "${profiles[@]}"; do
    link "$profile"
done

expect() { # expect NAME PATTERN FILE: the case passes when FILE has a line matching PATTERN
    if grep -Eq "$2" "$3"; then echo "$1: pass"; else echo "$1: FAIL (no line matching '$2' in $3)"; fail=1; fi
}
timed() { # timed LOG command...: runs it, keeps its output and status, prints the wall time
    local start end status=0
    start=$(date +%s.%N)
    "${@:2}" > "$1" 2>&1 || status=$?
    end=$(date +%s.%N)
    printf 'wall_s=%.3f status=%d\n' "$(echo "$end - $start" | bc)" "$status"
    return $status
}

for case in "${cases[@]}"; do
    echo "== $case, width $width"
    case $case in
    commands)
        for profile in "${profiles[@]}"; do
            log=$out/$profile-$width-hello.log
            timed "$log" julia "$profile" -e 'println(1+1)' || fail=1
            expect "$profile println(1+1)" '^2$' "$log"
        done
        ;;
    eval)
        program='include(ARGS[1]); f(x) = x + 1; for i in 1:30; f(i); end;
            println("first ", f(1), " ", JITStats.how(f, (Int,)));
            f(x) = x + 2; for i in 1:30; f(i); end;
            println("redefined ", f(1), " ", JITStats.how(f, (Int,)));
            loop(n) = (s = 0; for i in 1:n; s = xor(s, i); end; s);
            println("loop ", loop(10^6), " ", JITStats.how(loop, (Int,))); JITStats.report()'
        for profile in "${profiles[@]}"; do
            log=$out/$profile-$width-eval.log
            timed "$log" julia "$profile" -e "$program" -- "$here/jitstats.jl" || fail=1
            how=compiled
            [[ $profile == lean ]] && how=interpreted
            expect "$profile -e first" "^first 2 $how\$" "$log"
            expect "$profile -e redefined" "^redefined 3 $how\$" "$log"
            expect "$profile -e loop" "^loop 1000000 $how\$" "$log"
        done
        ;;
    script)
        for profile in "${profiles[@]}"; do
            policies=(default)
            [[ $profile == compiler ]] && policies=(no min yes all)
            for policy in "${policies[@]}"; do
                compile=()
                [[ $profile == compiler ]] && compile=(--compile="$policy")
                log=$out/$profile-$width-script-$policy.log
                timed "$log" julia "$profile" "${compile[@]}" "$here/script.jl" "$profile" "$policy" || fail=1
                grep -E '^(FAIL|STATS|TIMING)' "$log" || true
                expect "$profile script ($policy)" '^script: pass$' "$log"
            done
        done
        ;;
    boxed)
        for fixture in boxed-tier boxed-recursion boxed-cold; do
            log=$out/compiler-$width-$fixture.log
            (
                args=()
                [[ $fixture == boxed-tier ]] && args=(qualify)
                if [[ $fixture == boxed-cold ]]; then
                    export JULIA_WASM_TIER_MAX_COUNTERS=2 JULIA_WASM_TIER_BUDGET_MS=0 JULIA_WASM_TIER_BUDGET_SHARE=0
                fi
                timed "$log" julia compiler "$here/$fixture.jl" "${args[@]}"
            ) || fail=1
            expect "$fixture" "^$fixture: pass$" "$log"
        done
        ;;
    package)
        : "${WASI_JIT_DEPOT:?Set WASI_JIT_DEPOT to a depot that holds MsgPack}"
        env=$out/package-env
        mkdir -p "$env" "$out/depot"
        printf '[deps]\nMsgPack = "99f44e22-a591-53d1-9472-aa23ef4bd671"\n' > "$env/Project.toml"
        cat > "$env/Manifest.toml" <<'EOF'
manifest_format = "2.0"

[[deps.MsgPack]]
deps = ["Serialization"]
git-tree-sha1 = "efdce2e606ce3d8eb9d92cf41d47cee77f733f64"
uuid = "99f44e22-a591-53d1-9472-aa23ef4bd671"
version = "1.3.1"

[[deps.Serialization]]
uuid = "9e88b42a-f829-5b0c-bbe9-9e923198166b"
EOF
        for profile in "${profiles[@]}"; do
            log=$out/$profile-$width-package.log
            compile=()
            [[ $profile == compiler ]] && compile=(--compile=yes)
            JULIA_DEPOT_PATH="$out/depot:$(realpath "$WASI_JIT_DEPOT")" timed "$log" julia "$profile" \
                "${compile[@]}" --compiled-modules=no --project="$env" "$here/package.jl" "$profile" || fail=1
            grep -E '^(FAIL|STATS|TIMING|CENSUS)' "$log" || true
            expect "$profile package" '^package: pass$' "$log"
        done
        ;;
    repl)
        for profile in "${profiles[@]}"; do
            log=$out/$profile-$width-repl.log
            lean=()
            [[ $profile == lean ]] && lean=(--lean)
            rm -f "$out/$profile-$width-repl.history"
            JULIA_HISTORY=$out/$profile-$width-repl.history \
            python3 "$here/repl-pty.py" "${lean[@]}" --scale "${WASI_JIT_SCALE:-1}" \
                --transcript "$out/$profile-$width-repl.transcript" "$here/jitstats.jl" \
                "$(prefix "$profile")/bin/julia" --startup-file=no \
                | tee "$log" || fail=1
            expect "$profile repl" '^repl: pass$' "$log"
        done
        ;;
    latency)
        for profile in "${profiles[@]}"; do
            for i in 1 2 3; do
                log=$out/$profile-$width-latency-$i.log
                printf '%s run %s: ' "$profile" "$i"
                timed "$log" julia "$profile" -e 'println(1+1)' || fail=1
                printf '%s run %s first call: ' "$profile" "$i"
                timed "$log.call" julia "$profile" -e 'g(x) = 2x + 1; println(g(20))' || fail=1
            done
        done
        ;;
    *)
        echo "unknown case $case" >&2
        exit 2
        ;;
    esac
done
exit $fail
