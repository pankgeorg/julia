#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
#
# Runs the web host's checks in a headless browser, one browser at a time,
# and exits non-zero if any fails.
#
#   run-web-checks.sh [--quick]
#
# Environment:
#   BROWSER    browser executable (Chromium)
#   NODE       Node 24 (runs the local server only)
#   RUN        prefix for every server run (for example a resource limiter)
#   WORK       scratch directory (profiles, outputs)
#   SMALL32, SMALL64   directories holding instance.wasm (the compiler-free
#              image instance) and its Node output run.log, per width
#   INSTALL    an installed wasm64 Julia: bin/julia.wasm and share/julia
#   BUNDLE     the tar of INSTALL's share/julia (made if missing)
#   W3_32, W3_64   directories holding instance.wasm built with the stack and
#              interrupt checks of compiled code (the w3 fixture), per width
# --quick runs each case in a worker only.

set -u
here=$(cd "$(dirname "$0")" && pwd)
: "${BROWSER:?set BROWSER}" "${NODE:?set NODE}" "${WORK:?set WORK}"
: "${SMALL32:?}" "${SMALL64:?}" "${INSTALL:?}" "${BUNDLE:?}" "${W3_32:?}" "${W3_64:?}"
RUN=${RUN:-}
quick=0
[ "${1:-}" = --quick ] && quick=1
mkdir -p "$WORK/profiles"
if [ ! -f "$BUNDLE" ]; then
  tar --format=gnu --owner=0 --group=0 -cf "$BUNDLE" -C "$INSTALL" share/julia || exit 2
fi

failures=()
fail() { failures+=("$1"); echo "FAIL: $1"; }

# serve NAME CASE WHERE [options...]: runs the case; output in $WORK/NAME.out,
# log in $WORK/NAME.log; returns the page's status
serve() {
  local n=$1 c=$2 where=$3; shift 3
  rm -rf "$WORK/profiles/$n" "$WORK/profiles/$n.browser.log"
  (cd "$here" && $RUN "$NODE" serve.mjs --browser="$BROWSER" --profile="$WORK/profiles/$n" \
    --map=h=../.. --map=bin-cached="$INSTALL/bin" --map=b="$(dirname "$BUNDLE")" \
    --map=m32="$SMALL32" --map=m64="$SMALL64" --map=w3-32="$W3_32" --map=w3-64="$W3_64" --out="$WORK/$n.out" --timeout=900 \
    --query="case=/h/test/web/cases/$c.json&where=$where" "$@" /h/test/web/run.html) > "$WORK/$n.log" 2>&1
  local rc=$?
  grep -E 'started in|first byte|done:|FAILED|failed|error' "$WORK/$n.log" | sed "s/^/  $n: /"
  rm -rf "$WORK/profiles/$n"
  return $rc
}
wheres() { if [ $quick = 1 ]; then echo worker; else echo worker page; fi; }

echo "== engine probe (page and worker)"
rm -rf "$WORK/profiles/probe"
(cd "$here" && $RUN "$NODE" serve.mjs --browser="$BROWSER" --profile="$WORK/profiles/probe" --map=t=. \
  --timeout=300 /t/probe.html) > "$WORK/probe.log" 2>&1 || fail "probe"
rm -rf "$WORK/profiles/probe"
for k in '"jspiSuspends": true' '"memory64": "ok"' '"exnref": true' '"tailCall": true'; do
  [ "$(grep -c "$k" "$WORK/probe.log")" -eq 2 ] || fail "probe: $k in page and worker"
done
grep -E '"(userAgent|memory64MaxPagesReached|syncCompile8.1MiB|atomicsWait|opfsSyncAccess)"' "$WORK/probe.log" | sed 's/^/  /'

echo "== 1. the compiler-free image instance, wasm32 and wasm64"
for w in 32 64; do
  small=SMALL$w
  for where in $(wheres); do
    n=bake$w-$where
    serve $n bake$w $where || fail "$n: status $?"
    if [ -f "${!small}/run.log" ]; then
      head -n -1 "${!small}/run.log" | cmp -s - "$WORK/$n.out" || fail "$n: output differs from Node's run.log"
    fi
    grep -q '^bump(box) returned 41 and 42$' "$WORK/$n.out" || fail "$n: 41 and 42"
    grep -q '^image check: ok$' "$WORK/$n.out" || fail "$n: image check"
  done
done

echo "== 2. the command module (wasm64, 243 MB)"
for where in $(wheres); do
  serve e1-$where e-1plus1 $where || fail "e1-$where: status $?"
  [ "$(od -An -c "$WORK/e1-$where.out" | tr -s ' ')" = " 2 \n" ] || fail "e1-$where: output is not exactly 2"
done
serve stdin stdin worker || fail "stdin: status $?"
[ "$(cat "$WORK/stdin.out")" = 2 ] || fail "stdin: output"
serve workload workload worker || fail "workload: status $?"
sed 's/^/  /' "$WORK/workload.out"
[ "$(grep -c '^CHECK [^ ]* PASS' "$WORK/workload.out")" -eq 12 ] || fail "workload: 12 checks pass"
grep -q '^CHECKS DONE$' "$WORK/workload.out" || fail "workload: ran to the end"
for where in $(wheres); do
  serve interrupt-$where interrupt $where || fail "interrupt-$where: status $?"
  [ "$(grep -c '^InterruptException$' "$WORK/interrupt-$where.out")" -eq 2 ] || fail "interrupt-$where: two InterruptExceptions"
  grep 'STEP [37] expect' "$WORK/interrupt-$where.log" | sed "s/^/  interrupt-$where: /"
done

echo "== 3. the REPL on a terminal emulation"
for s in repl-basic repl-ctrld repl-interrupt; do
  for where in $(wheres); do
    serve $s-$where $s $where || fail "$s-$where: status $?"
    grep -q 'STEP [0-9]* exit expected 0: ok' "$WORK/$s-$where.log" || fail "$s-$where: exit step"
  done
done
grep -E 'STEP [0-9]+ expect "(InterruptException|julia> )"' "$WORK/repl-interrupt-worker.log" | sed 's/^/  repl-interrupt-worker: /'

echo "== 4. the engine's stack and interrupts in compiled code"
rm -rf "$WORK/profiles/stack"
(cd "$here" && $RUN "$NODE" serve.mjs --browser="$BROWSER" --profile="$WORK/profiles/stack" --map=h=../.. \
  --timeout=300 /h/test/web/stack.html) > "$WORK/stack.log" 2>&1 || fail "stack probe"
rm -rf "$WORK/profiles/stack"
for realm in page worker; do
  b=$(grep -oE "$realm \{\"realm\":\"$realm\",\"loaderBound\":\{[^}]*\}" "$WORK/stack.log" | grep -oE '"jspi":[0-9]+' | cut -d: -f2)
  echo "  $realm: JSPI execution stack at least ${b:-?} bytes"
  [ "${b:-0}" -ge 65536 ] || fail "stack probe: $realm JSPI bound"
done
for w in 32 64; do
  for where in $(wheres); do
    n=w3-so$w-$where
    serve $n w3-so$w $where || fail "$n: status $?"
    grep -E '^rec, round 2|^big' "$WORK/$n.out" | sed "s/^/  $n: /"
    n=w3-spin$w-$where
    serve $n w3-spin$w $where || fail "$n: status $?"
    grep -E '^spin ended' "$WORK/$n.out" | sed "s/^/  $n: /"
  done
done
serve overflow overflow worker || fail "overflow: status $?"
sed 's/^/  overflow: /' "$WORK/overflow.out"
for s in overflow-fatal-task overflow-fatal-root; do
  serve $s $s worker || fail "$s: status $?"
  grep -q 'not reached' "$WORK/$s.out" && fail "$s: the module ran after the engine's stack was exhausted"
done

echo "== a loop compiled by the scaffold producer, which emits no back-edge poll, in a worker (expected failure: Ctrl-C cannot reach it; the page stays responsive and ends the worker)"
serve spin repl-spin-compiled worker
rc=$?
if [ $rc -eq 0 ]; then fail "spin: the compiled loop is interruptible now: make it a check"
elif grep -q 'expect "InterruptException": FAILED' "$WORK/spin.log" && grep -q 'worker terminated' "$WORK/spin.log"; then
  echo "  EXPECTED FAILURE: no poll in a scaffold-compiled call-free loop (as on Node); the worker was terminated"
else fail "spin: status $rc without the expected diagnostic"; fi

echo "== cross-origin isolated: SharedArrayBuffer and Atomics.wait in a worker; the module unchanged"
rm -rf "$WORK/profiles/probe-iso"
(cd "$here" && $RUN "$NODE" serve.mjs --browser="$BROWSER" --profile="$WORK/profiles/probe-iso" --map=t=. \
  --isolate --timeout=300 /t/probe.html) > "$WORK/probe-iso.log" 2>&1 || fail "probe (isolated)"
rm -rf "$WORK/profiles/probe-iso"
grep -q '"crossOriginIsolated": true' "$WORK/probe-iso.log" || fail "isolated: crossOriginIsolated"
grep -E '"atomicsWait"' "$WORK/probe-iso.log" | sed 's/^/  /'
serve e1-isolated e-1plus1 worker --isolate || fail "e1-isolated: status $?"
[ "$(cat "$WORK/e1-isolated.out")" = 2 ] || fail "e1-isolated: output"

if pgrep -u "$(id -u)" -f "$WORK/profiles" > /dev/null; then fail "a browser is still running"; fi
if [ ${#failures[@]} -gt 0 ]; then
  echo "${#failures[@]} failed:"; printf '  %s\n' "${failures[@]}"; exit 1
fi
echo "all web checks passed"
