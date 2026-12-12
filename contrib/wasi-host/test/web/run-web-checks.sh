#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
#
# Runs the web host's checks in a headless browser, one browser at a time,
# and exits non-zero if any fails.
#
#   run-web-checks.sh [--quick]
#   run-web-checks.sh --case CASE WHERE [N] [serve.mjs options...]
#
# The first form runs every check; --quick skips the cases that need a page.
# The second runs cases/CASE.json N times (default 1) in WHERE (worker or
# page) and reports each run's status, for example
#   run-web-checks.sh --case e-1plus1 worker 10
#
#   --case persist worker   reload, crash and offline Pkg in a kept profile
#   --case persist-reload worker   write and verify after reopening, in a kept profile
#   --case persist-store worker   filesystem only, no Julia installation
#   --case packaged-store worker  delayed metadata and split-image digest relay
#
# Environment:
#   BROWSER    browser executable (Chromium, or Firefox if its name says so)
#   NODE       Node 24 (runs the local server only)
#   RUN        prefix for every server run (for example a resource limiter)
#   WORK       scratch directory (profiles, outputs)
#   INSTALL    an installed wasm64 Julia: bin/julia.wasm and share/julia
#   INSTALLED_WEB_HOST   set to 1 to serve the host modules from INSTALL/share/wasi-host
#   BUNDLE     optional reusable tar of INSTALL's share/julia (made if missing)
#   JIT_INSTALL  optional compiler command and standard libraries, in the same layout
#   JIT_BUNDLE   optional reusable tar for JIT_INSTALL
#   LOOP64     the directory holding julia.wasm that ../loop-poll/check.sh links
#              at wasm64 (its OUT/wasm64-O2-register)
#   FIXTURES64 directory from build-fixtures.sh, for the fatal task stack case
#   WEB_EXTENDED   set to 1 to run additional file, memory and signal cases.
#              Set FIXTURES32 to the wasm32 output of build-fixtures.sh as well.
#
# Every server runs as a child this script waits for, records its browser's
# process group in $WORK/pids, and must leave none of the browser's
# processes behind. SIGINT or SIGTERM to this script ends the running server
# (which ends its browser), kills whatever is left in every recorded group,
# and exits 130 or 143.

set -u
here=$(cd "$(dirname "$0")" && pwd)
quick=0 one=
if [ "${1:-}" = --quick ]; then quick=1; shift
elif [ "${1:-}" = --case ]; then one=$2; one_where=$3; shift 3
  one_n=1; if [[ "${1:-}" =~ ^[0-9]+$ ]]; then one_n=$1; shift; fi
fi
if [[ -z ${BROWSER:-} ]] || ! type -P -- "$BROWSER" >/dev/null || [[ -d $BROWSER ]]; then
  echo 'SKIP: web checks require an executable BROWSER'
  exit 0
fi
case $one in
  '') : "${INSTALL:?}" "${LOOP64:?}" "${FIXTURES64:?}" ;;
  hang) ;;
  jit-install|jit-install-csp|jit-install-throw)
    if [[ -z ${JIT_INSTALL:-} || ! -f $JIT_INSTALL/bin/julia.wasm ]]; then
      printf '%s: requires $JIT_INSTALL/bin/julia.wasm\n' "$one" >&2
      exit 2
    fi
    ;;
  spin-compiled64|stack-canary64) : "${LOOP64:?}" ;;
  fatal-stack-task) : "${FIXTURES64:?}" ;;
esac
: "${NODE:?set NODE}" "${WORK:?set WORK}"
RUN=${RUN:-}
mkdir -p "$WORK/profiles" "$WORK/pids"
WORK=$(realpath "$WORK") || exit 2
inputs=()
host_maps=(--map=h=../..)
if [[ ${INSTALLED_WEB_HOST:-0} == 1 ]]; then
  host=$(realpath "${INSTALL:?}/share/wasi-host") || exit 2
  host_maps=(--map=h/test/web=. --map=h="$host")
fi
if [[ ${WEB_EXTENDED:-0} == 1 && -z $one ]]; then : "${FIXTURES32:?}" "${FIXTURES64:?}"; fi
if [[ -n ${INSTALL:-} && $one != persist-store && $one != packaged-store && $one != hang && $one != spin-compiled64 && $one != stack-canary64 &&
      $one != fatal-stack-task && $one != jit-install* ]]; then
  if [[ -z ${BUNDLE:-} || ! -f $BUNDLE ]]; then
    BUNDLE=${BUNDLE:-"$WORK/julia-share.tar"}
    tar --format=gnu --owner=0 --group=0 -cf "$BUNDLE" -C "$INSTALL" share/julia || exit 2
  fi
  inputs+=(--map=bin-cached="$(realpath "$INSTALL/bin")" --file=/b/julia-share.tar="$(realpath "$BUNDLE")")
fi
if [[ -n ${JIT_INSTALL:-} && ( -z $one || $one == jit-install* ) ]]; then
  if [[ -z ${JIT_BUNDLE:-} || ! -f $JIT_BUNDLE ]]; then
    JIT_BUNDLE=${JIT_BUNDLE:-"$WORK/jit-share.tar"}
    tar --dereference --format=gnu --owner=0 --group=0 -cf "$JIT_BUNDLE" -C "$JIT_INSTALL" share/julia || exit 2
  fi
  inputs+=(--map=jit-cached="$(realpath "$JIT_INSTALL/bin")" --file=/b/jit-share.tar="$(realpath "$JIT_BUNDLE")")
fi
if [[ -n ${LOOP64:-} ]]; then inputs+=(--map=loop64="$(realpath "$LOOP64")"); fi
if [[ -n ${FIXTURES32:-} ]]; then inputs+=(--map=fixtures32="$(realpath "$FIXTURES32")"); fi
if [[ -n ${FIXTURES64:-} ]]; then inputs+=(--map=fixtures64="$(realpath "$FIXTURES64")"); fi

failures=()
fail() { failures+=("$1"); echo "FAIL: $1"; }

live_in_group() {
  local pids
  pids=$(pgrep -d , -g "$1") || return 0
  ps -o stat= -p "$pids" | awk 'NF && $1 !~ /^Z/'
}

# Live processes left in the browser groups recorded under $1 (default $WORK).
left_in() {
  local f g n=0
  for f in "${1:-$WORK}"/pids/*; do
    [ -f "$f" ] || continue
    g=$(cat "$f")
    n=$((n + $(live_in_group "$g" | wc -l)))
  done
  echo $n
}
reap_all() {
  local f
  for f in "${1:-$WORK}"/pids/*; do [ -f "$f" ] && kill -KILL -- "-$(cat "$f")" 2> /dev/null; done
  return 0
}
current=
nested=
starting=0
pending_signal=()
on_signal() {
  # A child must be recorded before its parent starts cleanup.
  if [ "$starting" -eq 1 ]; then
    pending_signal=("$@")
    return
  fi
  trap '' INT TERM
  echo "run-web-checks: $1: ending the running check"
  if [ -n "$current" ]; then
    kill -TERM "$current" 2> /dev/null
    wait "$current"
  fi
  reap_all
  if [ -n "$nested" ]; then reap_all "$nested"; fi
  sleep 0.5
  local left
  left=$(left_in)
  if [ -n "$nested" ]; then left=$((left + $(left_in "$nested"))); fi
  echo "run-web-checks: browser processes left: $left"
  exit "$2"
}
trap 'on_signal SIGINT 130' INT
trap 'on_signal SIGTERM 143' TERM

track_check() {
  current=$1
  starting=0
  if [ "${#pending_signal[@]}" -ne 0 ]; then on_signal "${pending_signal[@]}"; fi
}

# server NAME [serve.mjs options...] PAGE: runs serve.mjs with a fresh
# profile; log in $WORK/NAME.log; returns its status, or 126 when processes
# of the browser's tree outlive it.
server() {
  local n=$1; shift
  local profile=${shared_profile:-$WORK/profiles/$n}
  if [[ -z ${shared_profile:-} ]]; then rm -rf "$profile" "$profile.browser.log"; fi
  rm -f "$WORK/pids/$n"
  starting=1
  (cd "$here" && exec $RUN "$NODE" serve.mjs --browser="$BROWSER" --profile="$profile" \
    --pidfile="$WORK/pids/$n" "$@") > "$WORK/$n.log" 2>&1 &
  track_check "$!"
  wait "$current"
  local rc=$?
  current=
  if [[ -z ${shared_profile:-} ]]; then rm -rf "$profile"; fi
  if [ -f "$WORK/pids/$n" ] && [ -n "$(live_in_group "$(cat "$WORK/pids/$n")")" ]; then
    fail "$n: browser processes outlived the server"
    kill -KILL -- "-$(cat "$WORK/pids/$n")" 2> /dev/null
    return 126
  fi
  return $rc
}

# serve NAME CASE WHERE [options...]: runs the case; output in $WORK/NAME.out.
serve() {
  local n=$1 c=$2 where=$3; shift 3
  local rc
  if [[ $c == hang ]]; then
    server "$n" --map=h=../.. --timeout=900 "$@" /h/test/web/hang.html
    rc=$?
  else
    server "$n" "${host_maps[@]}" "${inputs[@]}" --out="$WORK/$n.out" \
      --file=/base/boot.jl=../../../../base/boot.jl \
      --file=/base/optimized_generics.jl=../../../../base/optimized_generics.jl \
      --timeout=900 --query="case=/h/test/web/cases/$c.json&where=$where" "$@" /h/test/web/run.html
    rc=$?
  fi
  if [[ $rc -eq 0 && $c == jit-install-csp ]] &&
      ! grep -qF 'CSP refused the generated WebAssembly module' "$WORK/profiles/$n.browser.log"; then
    echo 'FAILED: expected a wasm-eval CSP violation' >> "$WORK/$n.log"
    rc=1
  fi
  grep -E 'started in|first byte|done:|FAILED|failed|error|exited|left' "$WORK/$n.log" | sed "s/^/  $n: /"
  return $rc
}
# The services case's results, from $WORK/$1.out.
check_services() {
  local bad=0
  for k in 'SERVICE connect("127.0.0.1", 80): throws IOError: connect: connection refused (ECONNREFUSED)' \
    'SERVICE connect("192.0.2.1", 80): throws IOError: connect: network is unreachable (ENETUNREACH)' \
    'SERVICE loopback echo: returns "ping!"' 'SERVICE listen(8080): returns "listened"' \
    'SERVICE run(`true`): throws IOError: could not spawn `true`: function not implemented (ENOSYS)' \
    'SERVICE getaddrinfo("example.org"): throws DNSError: example.org, permanent failure (EAI_FAIL)' \
    'SERVICE getaddrinfo("12345::1"): throws DNSError: 12345::1, permanent failure (EAI_FAIL)' \
    'SERVICE getaddrinfo("256.1.1.1"): throws DNSError: 256.1.1.1, permanent failure (EAI_FAIL)' \
    'SERVICE getaddrinfo("1::2::3"): throws DNSError: 1::2::3, permanent failure (EAI_FAIL)' \
    'SERVICE getaddrinfo("::ffff:1.2.3.4"): returns ip"::ffff:102:304"' \
    'SERVICE chmod/stat round trip: returns "600"' 'SERVICES DONE'; do
    grep -qxF "$k" "$WORK/$1.out" || { fail "services: $k"; bad=1; }
  done
  return $bad
}

wheres() { if [ $quick = 1 ]; then echo worker; else echo worker page; fi; }

persistent_cases() {
  local where=$1
  shift
  local shared_profile
  shared_profile=$(mktemp -d "$WORK/profiles/persist.XXXXXXXX") || return 1
  local common=(--keep-profile --fresh-tab --port="$((20000 + RANDOM))" "$@")
  local rc=0
  if [[ $one == persist-store ]]; then
    server store-write --map=h=../.. "${common[@]}" --out="$WORK/store.json" \
      --query="where=$where&step=write" /h/test/web/idbfs-check.html &&
    server store-verify --map=h=../.. "${common[@]}" --file=/snap="$WORK/store.json" \
      --query="where=$where&step=verify&expected=/snap" /h/test/web/idbfs-check.html &&
    server store-client --map=h=../.. "${common[@]}" --query="where=page&step=client" /h/test/web/idbfs-check.html || rc=$?
  else
    local c cases=(write verify)
    if [[ $one != persist-reload ]]; then
      cases+=(crash-write crash-verify pkg-add pkg-use pkg-quota pkg-retry)
    fi
    for c in "${cases[@]}"; do
      serve "persist-$c" "persist-$c" "$where" "${common[@]}" --file=/expected.txt="$WORK/persist-write.out" ||
        { rc=$?; break; }
    done
    if [[ $rc == 0 && $one != persist-reload ]]; then
      grep -q 'WebPackage v0.1.0' "$WORK/persist-pkg-use.out" || rc=1
    fi
  fi
  rm -rf "$shared_profile"
  return "$rc"
}

packaged_store_cases() {
  local common=(--map=h=../.. --handler=packaged-store-server.mjs --timeout=45)
  local page=/h/test/web/packaged-store.html
  local query=relay
  if [[ ${BROWSER##*/} == *firefox* ]]; then query+='&force-digest'; fi
  server packaged-delay "${common[@]}" "$@" "$page" &&
    server packaged-relay "${common[@]}" --query="$query" "$@" "$page"
}

if [ -n "$one" ]; then
  passed=0
  for i in $(seq "$one_n"); do
    if [[ $one == persist || $one == persist-reload || $one == persist-store ]]; then
      persistent_cases "$one_where" "$@"
    elif [[ $one == packaged-store ]]; then
      packaged_store_cases "$@"
    else
      serve "case-$one-$one_where-$i" "$one" "$one_where" "$@"
    fi
    rc=$?
    if [ $rc -eq 0 ] && [ "$one" = services ]; then check_services "case-$one-$one_where-$i" || rc=1; fi
    echo "run $i of $one_n: status $rc"
    [ $rc -eq 0 ] && passed=$((passed + 1))
  done
  echo "$passed of $one_n passed"
  [ "$passed" -eq "$one_n" ]
  exit
fi

echo "== engine probe (page and worker)"
server probe --map=t=. --timeout=300 /t/probe.html || fail "probe"
for k in '"jspiSuspends": true' '"memory64": "ok"' '"exnref": true' '"tailCall": true'; do
  [ "$(grep -c "$k" "$WORK/probe.log")" -eq 2 ] || fail "probe: $k in page and worker"
done
grep -E '"(userAgent|memory64MaxPagesReached|syncCompile8.1MiB|atomicsWait|opfsSyncAccess)"' "$WORK/probe.log" | sed 's/^/  /'

echo "== the installed command (wasm64)"
for where in $(wheres); do
  serve e1-$where e-1plus1 $where || fail "e1-$where: status $?"
  [ "$(od -An -c "$WORK/e1-$where.out" | tr -s ' ')" = " 2 \n" ] || fail "e1-$where: output is not exactly 2"
done
serve cold-import cold-import worker || fail "cold-import: status $?"
serve stdin stdin worker || fail "stdin: status $?"
[ "$(cat "$WORK/stdin.out")" = 2 ] || fail "stdin: output"
if [ $quick = 0 ]; then
  serve stdin-page stdin page || fail "stdin-page: status $?"
  [ "$(cat "$WORK/stdin-page.out")" = 2 ] || fail "stdin-page: output"
fi
serve workload workload worker || fail "workload: status $?"
sed 's/^/  /' "$WORK/workload.out"
[ "$(grep -c '^CHECK [^ ]* PASS' "$WORK/workload.out")" -eq 12 ] || fail "workload: 12 checks pass"
grep -q '^CHECKS DONE$' "$WORK/workload.out" || fail "workload: ran to the end"
for where in $(wheres); do
  serve interrupt-$where interrupt $where || fail "interrupt-$where: status $?"
  [ "$(grep -c '^InterruptException$' "$WORK/interrupt-$where.out")" -eq 2 ] || fail "interrupt-$where: two InterruptExceptions"
  grep 'STEP [37] expect' "$WORK/interrupt-$where.log" | sed "s/^/  interrupt-$where: /"
done
serve services services worker || fail "services: status $?"
sed 's/^/  /' "$WORK/services.out"
check_services services
"$NODE" "$here/dns-check.mjs" > "$WORK/dns-check.log" 2>&1 || fail "dns-check: $(tail -1 "$WORK/dns-check.log")"
tail -1 "$WORK/dns-check.log" | sed 's/^/  /'
"$NODE" "$here/loopback-check.mjs" > "$WORK/loopback-check.log" 2>&1 || fail "loopback-check: $(tail -1 "$WORK/loopback-check.log")"
tail -1 "$WORK/loopback-check.log" | sed 's/^/  /'

if [[ -n ${JIT_INSTALL:-} ]]; then
  echo "== run-time code installation"
  for where in $(wheres); do
    serve jit-install-$where jit-install "$where" || fail "jit-install-$where: status $?"
  done
  if [ "$quick" = 0 ]; then
    for s in jit-install-csp jit-install-throw; do
      serve "$s" "$s" page || fail "$s: status $?"
    done
  fi
else
  echo 'SKIP: jit-install, jit-install-csp, jit-install-throw (JIT_INSTALL is unset or empty)'
fi

echo "== the REPL on a terminal emulation"
for s in repl-basic repl-ctrld repl-interrupt; do
  for where in $(wheres); do
    serve $s-$where $s $where || fail "$s-$where: status $?"
    grep -q 'STEP [0-9]* exit expected 0: ok' "$WORK/$s-$where.log" || fail "$s-$where: exit step"
  done
done
grep -E 'STEP [0-9]+ expect "(InterruptException|julia> )"' "$WORK/repl-interrupt-worker.log" | sed 's/^/  repl-interrupt-worker: /'

echo "== the engine's stack and interrupts in compiled code"
server stack --map=h=../.. --timeout=300 /h/test/web/stack.html || fail "stack probe"
python3 -I - "$WORK/stack.log" <<'EOF' || fail "stack probe: a JSPI bound below 64 KiB, or a recursion that did not end in a stack overflow"
import json, re, sys
ok = seen = 0
for line in open(sys.argv[1]):
    m = re.search(r'\] (page|worker) (\{.*\})$', line)
    if not m:
        continue
    r = json.loads(m.group(2))
    b = r['loaderBound']
    print(f"  {m.group(1)}: JSPI execution stack at least {b.get('jspi')} bytes, main {b.get('main')} "
          f"(measured in {b['ms']:.0f} ms){'; ' + str(b['errors']) if b['errors'] else ''}")
    seen += 1
    ok += b.get('jspi', 0) >= 65536 and r['main']['allOverflowed'] and r['jspi']['allOverflowed']
sys.exit(0 if seen == 2 and ok == 2 else 1)
EOF
serve overflow overflow worker || fail "overflow: status $?"
sed 's/^/  overflow: /' "$WORK/overflow.out"
for s in overflow-copy-task overflow-copy-root; do
  serve $s $s worker || fail "$s: status $?"
done
serve fatal-stack-task fatal-stack-task worker || fail "fatal-stack-task: status $?"
grep -q 'unexpected task return' "$WORK/fatal-stack-task.out" && fail "fatal-stack-task: task resumed"
serve stack-given e-1plus1 worker --query="case=/h/test/web/cases/e-1plus1.json&where=worker&engineStack=524288" \
  || fail "stack-given: status $?"
grep -q 'engine stack 524288 bytes (given)' "$WORK/stack-given.log" || fail "stack-given: the given value was not passed"
serve stack-unusable e-1plus1 worker --query="case=/h/test/web/cases/e-1plus1.json&where=worker&engineStack=4096"
grep -q 'engineStack 4096: the runtime uses 65536 to 1073741824 bytes' "$WORK/stack-unusable.log" \
  || fail "stack-unusable: a value the runtime ignores was not refused"

echo "== an interrupt ends a call-free loop compiled into the image, in a worker"
serve spin spin-compiled64 worker || fail "spin: status $?"

echo "== compiled recursion through 96 KiB frames: StackOverflowError, the canary below the stack limit intact, in a worker"
serve canary stack-canary64 worker || fail "canary: status $?"
grep -E '^(big|after big)' "$WORK/canary.out" | sed 's/^/  canary: /'

echo "== cross-origin isolated: SharedArrayBuffer and Atomics.wait in a worker; the module unchanged"
server probe-iso --map=t=. --isolate --timeout=300 /t/probe.html || fail "probe (isolated)"
grep -q '"crossOriginIsolated": true' "$WORK/probe-iso.log" || fail "isolated: crossOriginIsolated"
grep -E '"atomicsWait"' "$WORK/probe-iso.log" | sed 's/^/  /'
serve e1-isolated e-1plus1 worker --isolate || fail "e1-isolated: status $?"
[ "$(cat "$WORK/e1-isolated.out")" = 2 ] || fail "e1-isolated: output"

if [ "${WEB_EXTENDED:-0}" = 1 ]; then
  echo "== shared file mappings, file watch refusal, memory pressure and signal dispositions"
  for s in file-mapping file-watch gc-ceiling32 gc-ceiling64 signal-dispositions signal-default-term signal-default-pipe signal-self-int \
      signal-watch{,-terminal,-close-hup,-close-term,-observe-hup,-observe-term}{32,64} \
      signal-watch-{open-exit,close-before-poll,reopen-before-poll,libc-dispositions,callback-close}{32,64}; do
    for where in $(wheres); do
      serve "$s-$where" "$s" "$where" --timeout=150 || fail "$s-$where: status $?"
    done
  done
fi

echo "== the harness ends the browser's whole process tree"
server reap-timeout --map=h=../.. --timeout=8 /h/test/web/hang.html
rc=$?
echo "  induced timeout: status $rc; $(grep -o 'browser process tree: [0-9]* left' "$WORK/reap-timeout.log")"
[ $rc -eq 124 ] || fail "reap-timeout: status $rc, not 124"
# A run interrupted the way a terminal does (SIGINT to its process group)
# and the way a supervisor does (SIGTERM to the runner).
for sig in INT TERM; do
  nested=$WORK/interrupted-$sig
  rm -rf "$nested"
  set -m
  starting=1
  WORK=$nested "$0" --case hang worker > "$WORK/interrupted-$sig.log" 2>&1 &
  track_check "$!"
  set +m
  g=
  for i in $(seq 150); do
    g=$(cat "$nested"/pids/* 2> /dev/null)
    [ -n "$g" ] && [ "$(pgrep -g "$g" | wc -l)" -ge 3 ] && break
    sleep 0.2
  done
  had=0; [ -n "$g" ] && had=$(pgrep -g "$g" | wc -l)
  sleep 1
  if [ $sig = INT ]; then kill -INT -- "-$current"; else kill -TERM "$current"; fi
  wait "$current"
  rc=$?
  current=
  sleep 0.5
  left=$(left_in "$nested")
  echo "  runner interrupted by SIG$sig: status $rc; its browser had $had processes, $left left"
  [ "$had" -ge 3 ] || fail "interrupted-$sig: the browser did not start"
  [ "$left" -eq 0 ] || fail "interrupted-$sig: $left browser processes left"
  [ $rc -eq "$([ $sig = INT ] && echo 130 || echo 143)" ] || fail "interrupted-$sig: status $rc"
  nested=
done

[ "$(left_in)" -eq 0 ] || fail "browser processes are still running"
if pgrep -u "$(id -u)" -f "$WORK/profiles" > /dev/null; then fail "a browser is still running"; fi
if [ ${#failures[@]} -gt 0 ]; then
  echo "${#failures[@]} failed:"; printf '  %s\n' "${failures[@]}"; exit 1
fi
echo "all web checks passed"
