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
# Exits non-zero if the runner lists fewer tests than libuv-tests-expected.txt
# says, if listing or building fails, or if a test fails or times out, or a
# test file is not built, that libuv-tests-expected.txt does not list for
# this width.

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
EXPECTED="$HERE/libuv-tests-expected.txt"
listed() { # key: the reason libuv-tests-expected.txt gives for this width
  awk -F'\t' -v n="$1" -v w="wasm$W" '$1 == n && ($2 == "both" || $2 == w) {print $3}' "$EXPECTED"
}

# Leave out objects that refer to what WASI does not have.
rm -f "$OUT/runner.wasm"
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
[ -f "$OUT/runner.wasm" ] || { echo "linking the runner failed"; exit 1; }

fail=0
while IFS=: read -r b _; do
  if [ -z "$(listed "file:$b")" ]; then echo "UNEXPECTED not built: $b"; fail=1; fi
done < "$OUT/excluded.txt"
for b in $(awk -F'\t' -v w="wasm$W" '$1 ~ /^file:/ && ($2 == "both" || $2 == w) {print substr($1, 6)}' "$EXPECTED"); do
  grep -q "^$b:" "$OUT/excluded.txt" || echo "listed as not built, now built: $b"
done

: > "$OUT/results.txt"
mkdir -p "$OUT/cwd"
ln -sfn "$SRC/test" "$OUT/cwd/test"
if ! (cd "$OUT/cwd" && "$NODE" "$HERE/../run.mjs" "$OUT/runner.wasm") > "$OUT/list.txt"; then
  echo "listing the tests failed"; exit 1
fi
want=$(awk '$1 == "tests" {print $2}' "$EXPECTED")
have=$(grep -c . "$OUT/list.txt")
if [ "$have" -lt "${want:-1}" ]; then echo "the runner lists $have tests, not $want"; exit 1; fi
while read -r name timeout <&3; do
  t=$(( timeout / 1000 * 3 + 5 ))
  # The tests' fixed socket paths; a failed test leaves its socket behind.
  for p in /tmp/uv-test-sock /tmp/uv-test-sock2 /tmp/uv-test-sock3; do
    [ -S "$p" ] && [ -O "$p" ] && rm -f "$p"
  done
  (cd "$OUT/cwd" && timeout $t "$NODE" "$HERE/../run.mjs" "$OUT/runner.wasm" "$name" < /dev/null > "../log-$name.txt" 2>&1)
  r=$?
  case $r in
    0) s=pass ;;
    7) s=skip ;;
    3) s=not-built ;;
    124) s=timeout ;;
    *) s="fail($r)" ;;
  esac
  echo "$name $s" >> "$OUT/results.txt"
  expected=$(listed "$name")
  case $s in
    pass|skip|not-built) [ -n "$expected" ] && echo "expected to fail, now $s: $name" ;;
    *) if [ -z "$expected" ]; then echo "UNEXPECTED $s: $name"; fail=1; fi ;;
  esac
done 3< "$OUT/list.txt"
ran=$(grep -c . "$OUT/results.txt")
if [ "$ran" -ne "$have" ]; then echo "ran $ran of $have tests"; fail=1; fi
awk '{print $2}' "$OUT/results.txt" | sed 's/(.*//' | sort | uniq -c
exit $fail
