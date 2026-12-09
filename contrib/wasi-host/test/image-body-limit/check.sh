#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
# Usage: check.sh WASI_BUILD SCRATCH [MODE...]
#
# Builds an image of generated methods (generate.py) with the build's stage-0
# guest, through the stage driver and the image emitter, links it into the
# compiler-free command and runs it (run.jl), checking the module with
# `julia-image limits` and instantiating it on the build's Node. A large method
# has a body over the limit, a control method one under it.
#
# Routine modes (the default), each at a limit below the engines' so that
# small methods exercise the rule:
#   outline   nested handlers; the emitter moves regions into helpers, each
#             helper checks the linear stack, handlers move with their scope;
#             results are right across throws, rethrows, full collections and
#             task switches inside the moved code.
#   split     one long block; the emitter cuts it into helpers.
#   omit      nested handlers; with only its size-oriented choice the emitter
#             cannot fit the method, so the producer, run once more, leaves it
#             without code: the manifest records it and it runs interpreted.
#   mixed     as omit, for an inferred specialization with both entry points,
#             called directly by a compiled caller, next to the method's
#             compiled template.
# Slow modes, at the engines' limit (6-11 minutes each):
#   rule      the full rule on a body over the limit; a control just under it
#             (at least 90%) is left as it is.
#   rule-omit as omit, at the engines' limit.
# REPEAT=1 builds each mode twice and compares every output byte for byte.
# OPT sets the emitter's optimization level (default 2).
set -euo pipefail

build=$(realpath "$1")
out=$(realpath -m "$2")
shift 2
modes=("$@")
[[ ${#modes[@]} -eq 0 ]] && modes=(outline split omit mixed)
here=$(realpath "$(dirname "$0")")
tree=$(realpath "$here/../../../..")
cli="$build/cli"
setting() {
    make -s --no-print-directory -C "$cli" "print-$1" | sed -n "s/^$1=//p"
}
arch=$(setting ARCH)
bits=${arch#wasm}
node=$(setting WASI_NODE)
tool=$(setting WASI_JULIA_IMAGE)
seed="$cli/wasm-release/stage0"
layout="$cli/wasm-release/runtime-layout.txt"
features=+exception-handling,+tail-call
helper="$tree/contrib/wasm-image-stage.py"
engines=$(sed -n 's/^#define JL_WASM_MAX_FUNCTION_SIZE \([0-9]*\)$/\1/p' "$tree/src/wasm-limits.h")
mkdir -p "$out"

expect() {
    local what=$1 got=$2 want=$3
    if [[ $got != "$want" ]]; then
        printf 'FAIL %s: %s, expected %s\n' "$what" "$got" "$want"
        return 1
    fi
    printf 'ok   %s: %s\n' "$what" "$got"
}

# mode MODE: kind collect large control limit alternatives outcome
mode() {
    case $1 in
    outline) echo nested boxed 30 2 100000 outline retried ;;
    split) echo straight boxed 1000 2 20000 split retried ;;
    omit) echo nested boxed 30 2 100000 minsize omitted ;;
    mixed) echo try mixed 30 2 400000 minsize omitted ;;
    rule) echo try boxed 200 164 "$engines" minsize,outline,split retried ;;
    rule-omit) echo try boxed 200 2 "$engines" minsize omitted ;;
    *) return 1 ;;
    esac
}

# build DEST: the guest writes the unoptimized image, the stage driver emits it
# (running the guest again if the emitter asks it to omit methods), and the
# image is linked into the compiler-free command
build() {
    local dest=$1
    rm -rf "$dest"
    mkdir -p "$dest/input"
    python3 "$here/generate.py" "$large" "$control" "$kind" > "$dest/input/generated.jl"
    printf '#!/bin/sh\n[ "$1" = emit ] || exec "%s" "$@"\nshift\nexec "%s" emit --oversize-alternatives=%s %s "$@"\n' \
        "$tool" "$tool" "$alternatives" "$([[ $limit == "$engines" ]] || echo "--oversize-limit=$limit")" \
        > "$dest/emitter.sh"
    chmod +x "$dest/emitter.sh"
    # The guest sees one image root, as a staged image's producer does, so
    # that the runner makes its output reproducible.
    python3 "$helper" guest "$dest" "$dest/guest.log" "$tree" "$tree/Compiler" \
        bash -ec 'exec "$@" --image-dir="$WASI_STAGE_SOURCES::/image" --image-dir="$WASI_STAGE_TMP::/image/output" \
            --image-dir="'"$here"'::/image/fixture" --image-dir="'"$dest/input"'::/image/input" \
            --image-dir="'"$seed"'::/image/seed" "$0" \
            -J /image/seed/stage.ji --compile=min -C "native,'"$features"'" --startup-file=no -O1 -g1 \
            --compress-sysimage=no --output-unopt-bc /image/output/stage.a --output-ji /image/output/stage.ji -- \
            /image/fixture/collect.jl /image/input/generated.jl '"$collect" "$seed/julia.wasm" \
        "$node" --stack-size=16384 --wasm-stack-switching-stack-size=16384 "$tree/contrib/wasi-host/run.mjs" \
        --reproducible-image --env=JULIA_NUM_THREADS=1
    local start=$SECONDS
    python3 "$helper" emit "$dest" "$dest/emit.log" "$dest/emitter.sh" "$layout" "$arch" "$features" "${OPT:-2}"
    printf 'emit (with any replay of the guest): %s s\n' $((SECONDS - start))
    "$tool" verify "$dest/emitted/manifest.json" "$arch" "$layout" > /dev/null
    make -s -j4 -C "$cli" wasm-command JULIACODEGEN=none WASI_MODE=release \
        WASI_IMAGE_STAGE_DIR="$dest/command" WASI_IMAGE_MANIFEST="$dest/emitted/manifest.json" \
        WASI_IMAGE_OBJECTS= > "$dest/link.log"
    "$tool" limits "$dest/command/julia.wasm"
}

# same DEST AGAIN: the two builds wrote the same bytes
same() {
    local file differ=0
    for file in stage.a stage.ji emitted/manifest.json command/julia.wasm $(cd "$1" && ls emitted/*.o); do
        cmp -s "$1/$file" "$2/$file" || { printf 'differs: %s\n' "$file"; differ=1; }
    done
    expect "repeated build: same archive, heap, members, manifest and module" "$differ" 0
}

# manifest DEST: one line per recorded function, "list symbol name size final tried signature"
manifest() {
    python3 - "$1/emitted/manifest.json" <<'PY'
import json, sys
data = json.load(open(sys.argv[1]))
for entry in data.get("size_retries", []):
    print("retried", entry["symbol"], "-", entry["size"], entry["final_size"], ",".join(entry["tried"]), "-")
for entry in data["header"].get("omitted_methods", []):
    print("omitted", entry["symbol"], entry["name"], entry["size"], entry["final_size"], ",".join(entry["tried"]),
          entry["signature"])
PY
}

functions() {
    python3 "$here/body-sizes.py" "$1"/emitted/text*.o
}

calls() {
    python3 "$here/body-sizes.py" --calls "$1"/emitted/text*.o
}

run() {
    local dest=$1
    shift
    (cd "$tree/base" && "$node" --stack-size=16384 --wasm-stack-switching-stack-size=16384 \
        "$tree/contrib/wasi-host/run.mjs" --env=JULIA_NUM_THREADS=1 --dir="$here::/fixture" \
        "$dest/command/julia.wasm" --startup-file=no --compile=min /fixture/run.jl "$@") | tee "$dest/run.log"
}

st=0
for name in "${modes[@]}"; do
    spec=$(mode "$name") || { echo "unknown mode $name"; st=1; continue; }
    read -r kind collect large control limit alternatives outcome <<< "$spec"
    dest="$out/$arch-$name"
    printf '== %s: %s %s, %s/%s blocks, limit %s, alternatives %s\n' "$name" "$kind" "$collect" "$large" "$control" \
        "$limit" "$alternatives"
    build "$dest"
    if [[ ${REPEAT:-0} == 1 ]]; then
        build "$dest.again"
        same "$dest" "$dest.again" || st=1
    fi
    records=$(manifest "$dest")
    printf '%s\n' "$records"
    read -r list symbol method size final tried signature <<< "$records"
    expect "one record" "$(printf '%s\n' "$records" | grep -c .)" 1 || st=1
    expect "large: first body over the limit" "$((size > limit))" 1 || st=1
    if [[ $outcome == retried ]]; then
        expect "record" "$list $symbol" "retried japi1_body_limit_large_0" || st=1
        expect "large: body within the limit" "$((final <= limit))" 1 || st=1
        case $name in
        rule) expect "large: tried minsize first" "${tried%%,*}" minsize || st=1 ;;
        *) expect "large: tried" "$tried" "$name" || st=1 ;;
        esac
        parts=$(functions "$dest" | grep -c '^japi1_body_limit_large_0\.wasm_part' || true)
        checked=$(calls "$dest" | grep '^japi1_body_limit_large_0\.wasm_part[.0-9]* jl_wasm_stack_check$' | sort -u | wc -l)
        expect "every helper checks the linear stack ($parts helpers)" "$checked" "$parts" || st=1
        expect "the method still checks the linear stack" \
            "$(calls "$dest" | grep -c '^japi1_body_limit_large_0 jl_wasm_stack_check$' || true)" 1 || st=1
        if [[ $kind != straight ]]; then
            handlers=$(calls "$dest" | grep '^japi1_body_limit_large_0\.wasm_part[.0-9]* __wasm_setjmp$' | sort -u | wc -l)
            printf 'helpers holding handlers: %s\n' "$handlers"
            if [[ $name == outline ]]; then
                expect "handlers moved with their scope" "$((handlers > 0))" 1 || st=1
            fi
        fi
        cbody=$(functions "$dest" | sed -n 's/^japi1_body_limit_control_0 //p')
        printf 'control body: %s bytes (limit %s)\n' "$cbody" "$limit"
        if ((cbody * 10 >= limit * 9)); then
            expect "control: at most the limit" "$((cbody <= limit))" 1 || st=1
        fi
        expect "control: no helpers" "$(functions "$dest" | grep -c '^japi1_body_limit_control_0\.' || true)" 0 || st=1
        run "$dest" compiled compiled || st=1
        expect "results" "$(grep -c '^ok ' "$dest/run.log")" 2 || st=1
    else
        expect "emit log names the omission" "$(grep -c 'left without code' "$dest/emit.log")" 1 || st=1
        expect "omitted: tried" "$tried" minsize || st=1
        expect "omitted: name" "$method" body_limit_large || st=1
        if [[ $collect == mixed ]]; then
            spec=${symbol#julia_body_limit_large_}
            expect "omitted: the specialization" "$symbol" "julia_body_limit_large_$spec" || st=1
            expect "omitted: signature" "$signature" "Tuple{typeof(Base.body_limit_large), Any, Int$bits, Int$bits, Int$bits}" || st=1
            expect "both entry points gone" \
                "$(functions "$dest" | grep -cE "^(julia|jfptr)_body_limit_large_${spec}( |\.)" || true)" 0 || st=1
            expect "the template has code" "$(functions "$dest" | grep -c '^japi1_body_limit_large_0 ' || true)" 1 || st=1
            expect "the caller has code" "$(functions "$dest" | grep -c '^julia_body_limit_caller_[0-9]* ' || true)" 1 || st=1
            run "$dest" compiled compiled mixed || st=1
            expect "results" "$(grep -c '^ok ' "$dest/run.log")" 3 || st=1
        else
            expect "omitted: signature" "$signature" "Tuple{typeof(Base.body_limit_large), Vararg{Any, 4}}" || st=1
            expect "large: no code in the image" "$(functions "$dest" | grep -c '^japi1_body_limit_large_0' || true)" 0 || st=1
            run "$dest" interpreted compiled || st=1
            expect "results" "$(grep -c '^ok ' "$dest/run.log")" 2 || st=1
        fi
    fi
done
exit $st
