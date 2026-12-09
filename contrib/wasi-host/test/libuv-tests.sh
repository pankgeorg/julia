#!/bin/bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
#
# Builds libuv's own tests for one width and runs each in its own module.
#
#   libuv-tests.sh WIDTH RUNTIME_BUILD OUTDIR
#
# Uses the configured build's SDK and patched libuv. Writes excluded.txt with
# compile/link exclusions and results.txt with one status line per test.

set -u
W=$1
BUILD=$(cd "$2" && pwd) || exit 2
OUT=$(mkdir -p "$3" && cd "$3" && pwd) || exit 2
HERE=$(cd "$(dirname "$0")" && pwd)
: "${NODE:?Set NODE to a Node executable with JSPI}"
fixture_make=(make -j4 -C "$BUILD/cli" WASI_FIXTURE_ARCH="wasm$W" WASI_FIXTURE_DIR="$OUT" WASI_NODE="$NODE")
SRC=$("${fixture_make[@]}" --no-print-directory -s wasm-fixture-libuv-source) || exit 1
"${fixture_make[@]}" wasm-fixture-libuv-test-objects || exit 1

: > "$OUT/excluded.txt"
objs=()
for f in "$SRC"/test/test-*.c; do
  b=$(basename "$f" .c)
  result="$OUT/obj/$b.result"
  if [[ -s $result ]]; then
    cat "$result" >> "$OUT/excluded.txt"
  elif [[ -f $result && -f $OUT/obj/$b.o ]]; then
    objs+=("$OUT/obj/$b.o")
  else
    echo "missing compilation result for $b" >&2
    exit 1
  fi
done
EXPECTED="$HERE/libuv-tests-expected.txt"
listed() { # key: the reason libuv-tests-expected.txt gives for this width
  awk -F'\t' -v n="$1" -v w="wasm$W" '$1 == n && ($2 == "both" || $2 == w) {print $3}' "$EXPECTED"
}

# Leave out objects that refer to what WASI does not have.
linked=0
for round in 1 2 3 4 5 6 7 8; do
  if log=$("${fixture_make[@]}" wasm-fixture-libuv-tests "WASI_LIBUV_TEST_OBJECTS=${objs[*]}" 2>&1); then
    linked=1
    break
  fi
  bad=$(echo "$log" | sed -n 's/.*obj\/\(test-[^)]*\)\.o.*undefined symbol: \(.*\)/\1 \2/p' | sort -u -k1,1)
  [ -n "$bad" ] || { echo "$log" >&2; exit 1; }
  while read -r b sym; do
    echo "$b: link: undefined symbol $sym" >> "$OUT/excluded.txt"
    objs=("${objs[@]/$OUT\/obj\/$b.o}")
  done <<< "$bad"
  objs=($(printf '%s\n' "${objs[@]}" | grep .))
done
[[ $linked == 1 && -f $OUT/libuv-tests.wasm ]] || { echo "linking the runner failed"; exit 1; }

fail=0
while IFS=: read -r b _; do
  if [ -z "$(listed "file:$b")" ]; then echo "UNEXPECTED not built: $b"; fail=1; fi
done < "$OUT/excluded.txt"
for b in $(awk -F'\t' -v w="wasm$W" '$1 ~ /^file:/ && ($2 == "both" || $2 == w) {print substr($1, 6)}' "$EXPECTED"); do
  grep -q "^$b:" "$OUT/excluded.txt" || echo "listed as not built, now built: $b"
done

: > "$OUT/results.txt"
mkdir -p "$OUT/cwd" "$OUT/tmp"
ln -sfn "$SRC/test" "$OUT/cwd/test"
host=("$NODE" "$HERE/../run.mjs" --dir=/ --dir="$OUT/tmp::/tmp" --allow-processes --host-env)
if ! (cd "$OUT/cwd" && "${host[@]}" "$OUT/libuv-tests.wasm") > "$OUT/list.txt"; then
  echo "listing the tests failed"; exit 1
fi
want=$(awk '$1 == "tests" {print $2}' "$EXPECTED")
have=$(grep -c . "$OUT/list.txt")
if [ "$have" -lt "${want:-1}" ]; then echo "the runner lists $have tests, not $want"; exit 1; fi
while read -r name timeout <&3; do
  t=$(( timeout / 1000 * 3 + 5 ))
  # The tests' fixed socket paths; a failed test leaves its socket behind.
  for p in "$OUT/tmp"/uv-test-sock{,2,3}; do
    [ -S "$p" ] && [ -O "$p" ] && rm -f "$p"
  done
  (cd "$OUT/cwd" && timeout "$t" "${host[@]}" "$OUT/libuv-tests.wasm" "$name" < /dev/null > "../log-$name.txt" 2>&1)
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
