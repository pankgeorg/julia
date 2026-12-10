#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
# Usage: check.sh WASI_BUILD SCRATCH [MODE...]
#
# Compiles fixture.jl into an image with the build's stage-0 guest, links it into
# the compiler-free command, and checks where the polls of compiled code are:
#   ir         in the optimized code: which loops poll, and how
#   vectorize  with simd128, loops vectorize as they do without polls
#   results    the fixtures return what the interpreter returns
#   interrupt  each long computation ends in InterruptException with its function in
#              the backtrace, a deleted loop at once
#   safety     heap values survive an interrupt, delivering one allocates nothing, and
#              none is delivered in a GC-safe region or with signals deferred
#   exit       with exit_on_sigint, an interrupt in a compiled loop exits with 130
#   stack      recursion through 96 KiB frames ends in StackOverflowError, a canary
#              64 to 16 KiB below the stack limit stays intact, and a compiled call
#              returns afterwards
#   cost       prints per-iteration and per-call costs (no check)
# Default: ir vectorize results interrupt safety exit stack. POLL=none|memory|register passes
# -julia-wasm-loop-poll to the emitter (default register; empty passes nothing)
# for comparisons, OPT sets its optimization level (default 2), TIMEOUT bounds
# the interrupt run in seconds (default 600). CLOSED_FORM=no, implied by OPT=0,
# leaves out the cases that end only once a loop is evaluated in closed form.
set -euo pipefail

build=$(realpath "$1")
out=$(realpath -m "$2")
shift 2
modes=("$@")
[[ ${#modes[@]} -eq 0 ]] && modes=(ir vectorize results interrupt safety exit stack)
here=$(realpath "$(dirname "$0")")
tree=$(realpath "$here/../../../..")
cli="$build/cli"
setting() {
    make -s --no-print-directory -C "$cli" "print-$1" | sed -n "s/^$1=//p"
}
arch=$(setting ARCH)
node=$(setting WASI_NODE)
tool=$(setting WASI_JULIA_IMAGE)
bindir=$(setting WASI_TOOLCHAIN_BINDIR)
seed="$cli/wasm-release/stage0/julia.wasm"
layout="$cli/wasm-release/runtime-layout.txt"
features=+exception-handling,+tail-call
poll=${POLL-register}
opt=${OPT:-2}
flags=()
skip='^$'
if [[ ${CLOSED_FORM:-yes} == no || $opt == 0 ]]; then
    flags=(no-closed-form)
    skip='^count\(10\^18\)'
fi
mkdir -p "$out"

run() {
    local module=$1
    shift
    (cd "$tree/base" && "$node" --stack-size=16384 --wasm-stack-switching-stack-size=16384 \
        "$tree/contrib/wasi-host/run.mjs" --dir=/ --env=JULIA_NUM_THREADS=1 \
        "$module" --startup-file=no "$@")
}

# compile DEST FEATURES: the guest infers the fixture and writes its unoptimized image
compile() {
    local dest=$1 feats=$2
    mkdir -p "$dest"
    if [[ -s $dest/input.a && -s $dest/input.ji && $dest/input.a -nt $here/fixture.jl &&
          $dest/input.a -nt $seed && "$(cat "$dest/features" 2>/dev/null)" == "$feats" ]]; then
        return
    fi
    rm -f "$dest/input.a" "$dest/input.ji"
    printf 'Core.include(Main, "%s/fixture.jl")\nCore.include(Main, "%s/collect.jl")\n' "$here" "$here" > "$dest/build.jl"
    run "$seed" -J "$(dirname "$seed")/stage.ji" --compile=min -C "native,$feats" --compress-sysimage=no \
        --output-unopt-bc "$dest/input.a" --output-ji "$dest/input.ji" "$dest/build.jl"
    test -s "$dest/input.a" && test -s "$dest/input.ji"
    printf '%s' "$feats" > "$dest/features"
}

# emit DEST FEATURES: optimized objects and bitcode, and the optimized IR as text
emit() {
    local dest=$1 feats=$2
    rm -rf "$dest/emitted"
    JULIA_LLVM_ARGS=${poll:+-julia-wasm-loop-poll=$poll} "$tool" emit --runtime-layout "$layout" --heap "$dest/input.ji" \
        "$arch-unknown-wasip1" generic "$feats" "$opt" 0 "$dest/input.a" "$dest/emitted" object bitcode
    "$tool" verify "$dest/emitted/manifest.json" "$arch" "$layout" > /dev/null
    for bc in "$dest/emitted"/*.bc; do
        "$bindir/opt" -passes=verify -disable-output "$bc"
        "$bindir/llvm-dis" "$bc" -o -
    done > "$dest/opt.ll"
}

link() {
    local dest=$1
    make -j4 -C "$cli" wasm-command JULIACODEGEN=none WASI_MODE=release \
        WASI_IMAGE_STAGE_DIR="$dest/link" WASI_IMAGE_MANIFEST="$dest/emitted/manifest.json" > "$dest/link.log"
    cp "$dest/link/julia.wasm" "$dest/julia.wasm"
}

# body NAME IR: the optimized body of the fixture function NAME
body() {
    awk -v name="$1" '
        /^define / { inside = ($0 ~ ("@\"?julia_" name "_[0-9]+\"?\\(")) }
        inside { print }
        /^}/ { inside = 0 }' "$2"
}
polls() {
    body "$1" "$2" | grep -c 'call void @jl_wasm_loop_poll()' || true
}
expect() {
    local what=$1 got=$2 want=$3
    if [[ $got != "$want" ]]; then
        printf 'FAIL %s: %s, expected %s\n' "$what" "$got" "$want"
        return 1
    fi
    printf 'ok   %s: %s\n' "$what" "$got"
}

main="$out/$arch-O$opt-${poll:-default}"
st=0
compile "$out/$arch-input" "$features"
mkdir -p "$main"
cp "$out/$arch-input/input.a" "$out/$arch-input/input.ji" "$main/"
emit "$main" "$features"
link "$main"

for mode in "${modes[@]}"; do
    case $mode in
    ir)
        ir="$main/opt.ll"
        body count "$ir" | grep -q . || { echo "FAIL no body for count"; st=1; }
        expect "count: loop evaluated in closed form, polls" "$(polls count "$ir")" 0 || st=1
        expect "mix: polls" "$(polls mix "$ir")" 1 || st=1
        expect "nest_bounded: polls (the outer loop only)" "$(polls nest_bounded "$ir")" 1 || st=1
        expect "nest: polls (each loop)" "$(polls nest "$ir")" 2 || st=1
        expect "fib: loop polls" "$(polls fib "$ir")" 0 || st=1
        expect "fib: stack checks" "$(body fib "$ir" | grep -c 'call void @jl_wasm_stack_check()')" 1 || st=1
        expect "big: 96 KiB frame" "$(body big "$ir" | grep -c 'alloca \[12288 x i64\]')" 1 || st=1
        expect "big: stack checks" "$(body big "$ir" | grep -c 'call void @jl_wasm_stack_check()')" 1 || st=1
        if [[ $poll == register ]]; then
            # the inner loop of mix keeps the budget in a register: one load on entry and
            # one after the poll, one store at the exit
            expect "mix: budget loads" "$(body mix "$ir" | grep -c 'load i32, ptr @jl_wasm_loop_budget')" 2 || st=1
            expect "mix: budget stores" "$(body mix "$ir" | grep -c 'store i32 .*, ptr @jl_wasm_loop_budget')" 1 || st=1
        fi
        ;;
    vectorize)
        # The poll is placed after vectorization: with simd128, each loop has as many
        # vector operations as with no poll at all, and hsum is vectorized and polls.
        simd="$out/$arch-simd128-O$opt-${poll:-default}"
        bare="$out/$arch-simd128-O$opt-none"
        compile "$out/$arch-simd128-input" "$features,+simd128"
        for d in "$simd" "$bare"; do
            mkdir -p "$d"
            cp "$out/$arch-simd128-input/input.a" "$out/$arch-simd128-input/input.ji" "$d/"
        done
        emit "$simd" "$features,+simd128"
        poll=none emit "$bare" "$features,+simd128"
        vector_ops() {
            body "$1" "$2" | grep -E '= .*<[0-9]+ x (double|i64|i32)>' | grep -cv '= phi ' || true
        }
        expect "hsum with simd128: vector operations" \
            "$( (( $(vector_ops hsum "$simd/opt.ll") > 0 )) && echo yes || echo no)" yes || st=1
        expect "hsum with simd128: polls" "$( (( $(polls hsum "$simd/opt.ll") > 0 )) && echo yes || echo no)" yes || st=1
        for f in hsum isum vsum axpyNOT. matvecNOT.; do
            expect "$f with simd128: vector operations as without polls" \
                "$(vector_ops "$f" "$simd/opt.ll")" "$(vector_ops "$f" "$bare/opt.ll")" || st=1
        done
        "$bindir/llvm-objdump" -d --no-show-raw-insn "$simd"/emitted/text*.o > "$simd/text.dis"
        expect "object: i64x2 arithmetic" "$(grep -Eq 'i64x2\.(add|shr_u)' "$simd/text.dis" && echo yes || echo no)" yes || st=1
        ;;
    results)
        run "$main/julia.wasm" --compile=min "$here/run.jl" results "${flags[@]}" | tee "$main/results.log"
        expect "results agree with native Julia" \
            "$(cmp -s <(grep -v '^loop-poll' "$main/results.log" | sed -E 's/Int64\((-?[0-9]+)\)/\1/g') \
                      <(grep -Ev "$skip" "$here/results.txt") && echo yes || echo no)" yes || st=1
        ;;
    interrupt)
        python3 "$here/interrupt.py" 1.0 "${TIMEOUT:-600}" "$node" --stack-size=16384 --wasm-stack-switching-stack-size=16384 \
            "$tree/contrib/wasi-host/run.mjs" --dir=/ --env=JULIA_NUM_THREADS=1 \
            "$main/julia.wasm" --startup-file=no --compile=min "$here/run.jl" interrupt "${flags[@]}" | tee "$main/interrupt.log"
        [[ ${#flags[@]} -gt 0 ]] ||
        expect "deleted loop returns at once" \
            "$(grep -Eq '^END count-deleted after [0-9] ms: returned (1000000000000000000|Int64\(1000000000000000000\))$' "$main/interrupt.log" && echo yes || echo no)" yes || st=1
        for f in mix:mix hsum-vectorizable:hsum nest:nest nest-bounded:nest_bounded callloop:callloop fib-recursion:fib; do
            expect "${f%%:*} ends in InterruptException" \
                "$(grep -Eq "^END ${f%%:*} after [0-9]+ ms: InterruptException$" "$main/interrupt.log" && echo yes || echo no)" yes || st=1
            expect "${f%%:*}: ${f#*:} in the backtrace" \
                "$(grep -Eq "^TRACE ${f%%:*}:( .*)? :?${f#*:}( |$)" "$main/interrupt.log" && echo yes || echo no)" yes || st=1
        done
        expect "status" "$(tail -n 1 "$main/interrupt.log")" "status 0" || st=1
        ;;
    safety)
        python3 "$here/interrupt.py" 1.0 "${TIMEOUT:-600}" "$node" --stack-size=16384 --wasm-stack-switching-stack-size=16384 \
            "$tree/contrib/wasi-host/run.mjs" --dir=/ --env=JULIA_NUM_THREADS=1 \
            "$main/julia.wasm" --startup-file=no --compile=min "$here/run.jl" safety | tee "$main/safety.log"
        returned() {
            sed -nE "s/^END $1 after [0-9]+ ms: returned (Int64\()?(-?[0-9]+)\)?$/\2/p" "$main/safety.log"
        }
        after_ms() {
            sed -nE "s/^END $1 after ([0-9]+) ms: InterruptException$/\1/p" "$main/safety.log"
        }
        expect "interrupt delivery allocates nothing: bytes" "$(returned interrupt-bytes)" 0 || st=1
        expect "keep-loop: heap values intact after a collection in the handler" "$(returned keep-loop)" 40000000000022 || st=1
        expect "keep-entry: heap value intact after a collection in the handler" "$(returned keep-entry)" 11 || st=1
        for f in gc-safe-self deferred-self; do
            ms=$(after_ms $f)
            expect "$f: delivered once the region is left" "$( [[ -n $ms ]] && (( ms >= 1500 )) && echo yes || echo "no (${ms:-none} ms)")" yes || st=1
        done
        expect "status" "$(tail -n 1 "$main/safety.log")" "status 0" || st=1
        ;;
    exit)
        python3 "$here/interrupt.py" 1.0 "${TIMEOUT:-600}" "$node" --stack-size=16384 --wasm-stack-switching-stack-size=16384 \
            "$tree/contrib/wasi-host/run.mjs" --dir=/ --env=JULIA_NUM_THREADS=1 \
            "$main/julia.wasm" --startup-file=no --compile=min "$here/run.jl" exit | tee "$main/exit.log"
        expect "exit_on_sigint: the interrupted loop exits" "$(grep -c '^END exit' "$main/exit.log")" 0 || st=1
        expect "exit_on_sigint: status" "$(tail -n 1 "$main/exit.log")" "status 130" || st=1
        ;;
    stack)
        run "$main/julia.wasm" --compile=min "$here/run.jl" stack | tee "$main/stack.log"
        expect "big: StackOverflowError, canary bytes intact" \
            "$(sed -nE 's/^big \(96 KiB frames\): (.*) at depth [0-9]+; canary .*: ([0-9]+ of [0-9]+) bytes intact$/\1, \2/p' "$main/stack.log")" \
            "StackOverflowError, 49152 of 49152" || st=1
        expect "a compiled call after the overflow" \
            "$(sed -n 's/^after big, //p' "$main/stack.log" | sed -E 's/Int64\((-?[0-9]+)\)/\1/g')" \
            "$(grep '^mix(1000) = ' "$here/results.txt")" || st=1
        ;;
    cost)
        run "$main/julia.wasm" --compile=min "$here/run.jl" cost "${flags[@]}" | tee "$main/cost.log"
        ;;
    *) echo "unknown mode $mode"; st=1 ;;
    esac
done
exit $st
