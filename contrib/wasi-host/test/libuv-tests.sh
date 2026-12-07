#!/bin/bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
#
# Builds libuv's own tests for one width and runs each in its own module.
#
#   libuv-tests.sh WIDTH LIBUV_SRC LIBUV_LIB OUTDIR
#
# WIDTH is 32 or 64; LIBUV_LIB is the libuv.a built for it. Uses $CC (a
# clang for wasm32/wasm64-wasip1 with $CFLAGS) and $NODE. Writes to OUTDIR:
#   excluded.txt  test files left out, with the compiler's or linker's reason
#   results.txt   one line per test: name, pass/skip/fail/timeout/not-built
# Exits non-zero if a test fails or times out that libuv-tests-expected.txt
# does not list for this width.

set -u
W=$1; SRC=$(cd "$2" && pwd); LIB=$(cd "$(dirname "$3")" && pwd)/$(basename "$3")
mkdir -p "$4/obj"; OUT=$(cd "$4" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
: > "$OUT/excluded.txt"
FLAGS="--target=wasm$W-wasip1 $CFLAGS -I$SRC/include -I$SRC/test -w -include $HERE/libuv-test-wasi.h"

objs=()
for f in "$SRC"/test/test-*.c; do
  b=$(basename "$f" .c)
  if err=$($CC $FLAGS -c "$f" -o "$OUT/obj/$b.o" 2>&1); then
    objs+=("$OUT/obj/$b.o")
  else
    echo "$b: compile: $(echo "$err" | grep -m1 'error:' | sed 's/.*error: //')" >> "$OUT/excluded.txt"
  fi
done
$CC $FLAGS -c "$HERE/libuv-runner.c" -o "$OUT/obj/runner.o" || exit 1

# Leave out objects that refer to what WASI does not have.
for round in 1 2 3 4 5 6 7 8; do
  log=$($CC --target=wasm$W-wasip1 $LDFLAGS -o "$OUT/runner.wasm" "$OUT/obj/runner.o" "${objs[@]}" "$LIB" $LIBS 2>&1) && break
  bad=$(echo "$log" | sed -n 's/.*obj\/\(test-[^)]*\)\.o.*undefined symbol: \(.*\)/\1 \2/p' | sort -u -k1,1)
  [ -n "$bad" ] || { echo "$log" >&2; exit 1; }
  while read -r b sym; do
    echo "$b: link: undefined symbol $sym" >> "$OUT/excluded.txt"
    objs=("${objs[@]/$OUT\/obj\/$b.o}")
  done <<< "$bad"
  objs=($(printf '%s\n' "${objs[@]}" | grep .))
done

: > "$OUT/results.txt"
fail=0
mkdir -p "$OUT/cwd"
ln -sfn "$SRC/test" "$OUT/cwd/test"
while read -r name timeout; do
  t=$(( timeout / 1000 * 3 + 5 ))
  # The tests' fixed socket paths; a failed test leaves its socket behind.
  for p in /tmp/uv-test-sock /tmp/uv-test-sock2 /tmp/uv-test-sock3; do
    [ -S "$p" ] && [ -O "$p" ] && rm -f "$p"
  done
  (cd "$OUT/cwd" && timeout $t "$NODE" "$HERE/../run.mjs" "$OUT/runner.wasm" "$name" > "../log-$name.txt" 2>&1)
  r=$?
  case $r in
    0) s=pass ;;
    7) s=skip ;;
    3) s=not-built ;;
    124) s=timeout ;;
    *) s="fail($r)" ;;
  esac
  echo "$name $s" >> "$OUT/results.txt"
  expected=$(awk -F'\t' -v n="$name" -v w="wasm$W" '$1 == n && ($2 == "both" || $2 == w) {print $3}' "$HERE/libuv-tests-expected.txt")
  case $s in
    pass|skip|not-built) [ -n "$expected" ] && echo "expected to fail, now $s: $name" ;;
    *) if [ -z "$expected" ]; then echo "UNEXPECTED $s: $name"; fail=1; fi ;;
  esac
done < <(cd "$OUT/cwd" && "$NODE" "$HERE/../run.mjs" "$OUT/runner.wasm")
awk '{print $2}' "$OUT/results.txt" | sed 's/(.*//' | sort | uniq -c
exit $fail
