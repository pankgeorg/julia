#!/bin/bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
#
#   run-checks.sh [--width 32|64] [--stack | --libuv-tests | --spawn-fds | --fs |
#       --child-output | --pipe-relay | --signal-exit | --signals | --paths |
#       --gmp-faults | --image-ffi | --split-image | --zero-length-pipe |
#       --repl-eof | --julia] WORKDIR
#
# With no selection every host check runs; --libuv-tests adds libuv's own
# tests to that. The other options select one group. NODE selects Node with
# JSPI. RUNTIME_BUILD32 and RUNTIME_BUILD64 are the configured Julia runtime
# builds. Only the selected build is needed with --width. WORKDIR receives the
# modules and test results. A fixture that fails to build fails the run and
# skips only the checks that use it. --gmp-faults also needs
# WASI_TOOLCHAIN_BINDIR and WASI_SYSROOT for check-gmp-faults.sh. --image-ffi
# links the seed of an IR-only build (wasm-fixture-image-ffi, WASI_JULIA_PRODUCER)
# and checks the foreign calls its code makes. INSTALL, an
# installed wasm64 Julia, adds its signal exit to --signal-exit; --julia runs
# the Julia scripts of the host services on it. --repl-eof selects only the
# installed Julia terminal EOF check. Both need no runtime build.
# --split-image needs Python 3 and checks both widths without a runtime build.
# --stack checks deep calls on an installed wasm64 Julia with the default
# 16 MiB linear stack and a host stack large enough to exercise it.

set -u
widths=(32 64)
group=all
usage() {
  sed -n '4,7s/^# *//p' "$0" >&2
  exit 2
}
while [[ ${1:-} == --* ]]; do
  case $1 in
    --width)
      case ${2:-} in 32|64) widths=("$2"); shift ;; *) usage ;; esac ;;
    --libuv-tests|--spawn-fds|--fs|--child-output|--pipe-relay|--signal-exit|--signals|--paths|--gmp-faults|--image-ffi|--split-image|--zero-length-pipe|--repl-eof|--julia)
      [[ $group == all ]] || usage
      group=${1#--} ;;
    --stack)
      [[ $group == all ]] || usage
      group=stack ;;
    *) usage ;;
  esac
  shift
done
[[ $# == 1 ]] || usage
: "${NODE:?Set NODE to a Node executable with JSPI}"
START=$PWD
WORK=$(mkdir -p "$1" && cd "$1" && pwd) || exit 1
HERE=$(cd "$(dirname "$0")" && pwd)
HOST="$HERE/../run.mjs"
if [[ $group == julia || $group == repl-eof || $group == stack ]]; then
  : "${INSTALL:?Set INSTALL to an installed wasm64 Julia}"
  if [[ ! -f $INSTALL/bin/julia || ! -x $INSTALL/bin/julia ]]; then
    echo "--$group requires an executable at $INSTALL/bin/julia" >&2
    exit 1
  fi
fi
[[ $group != stack ]] || widths=()
if [[ -n ${INSTALL:-} ]]; then INSTALL=$(cd "$INSTALL" && pwd) || exit 1; fi
export WASI_TEST_NODE="$NODE" WASI_TEST_LOADER="$HOST"
MODULE=$(sed -n 's/^#define JL_WASM_HOST_MODULE "\([A-Za-z0-9_]*\)".*/\1/p' "$HERE/../../../src/wasm-host.h")
[ -n "$MODULE" ] || { echo "src/wasm-host.h defines no JL_WASM_HOST_MODULE"; exit 1; }
failed=()

check() { # name command...
  local name=$1; shift
  echo "---- $name"
  if "$@"; then echo "---- $name: ok"; else echo "---- $name: FAILED (status $?)"; failed+=("$name"); fi
}

# Runs a command; passes if it exits 0 and prints at least N lines "ok ...",
# so that a check that stops checking fails.
oks() { # N command...
  local n=$1 out s; shift
  out=$("$@" 2>&1); s=$?
  printf '%s\n' "$out"
  [ $s = 0 ] || return $s
  [ "$(printf '%s\n' "$out" | grep -c '^ok ')" -ge "$n" ] || { echo "fewer than $n checks reported ok"; return 1; }
}

mapping_exit_conflict() {
  local output status
  output=$(timeout 30 "$NODE" "$HOST" "$1" exit-conflict 2>&1)
  status=$?
  printf '%s\n' "$output"
  [ "$status" = 1 ] && [[ $output == *"mmap write-back at exit:"* ]] &&
    [ "$(cat mapping.bin)" = F ]
}

# The values t8-modes compares with.
export TEST_UID=$(id -u) TEST_GID=$(id -g) TEST_UMASK=$(umask)

root_chown_error() {
  local gid=0 error
  # Guest group zero maps to host 65534 when the process group is zero.
  if [[ $TEST_GID == 0 ]]; then gid=65534; fi
  if [[ -r /proc/self/uid_map && -r /proc/self/gid_map ]] &&
    error=$(awk -v gid="$gid" '
      FILENAME == ARGV[1] && $1 == 0 && $3 > 0 { uid_mapped = 1 }
      FILENAME == ARGV[2] && $1 <= gid && gid - $1 < $3 { gid_mapped = 1 }
      END { print uid_mapped && gid_mapped ? "EPERM" : "EINVAL" }
    ' /proc/self/uid_map /proc/self/gid_map); then
    printf '%s\n' "$error"
  elif [[ $OSTYPE == linux* && $TEST_UID != 0 ]]; then
    local probe status=0
    probe=$(mktemp .chown-probe.XXXXXXXX) || return 1
    "$NODE" - "$probe" "$gid" <<'JS' || status=$?
const { chownSync } = require('node:fs');
try {
  chownSync(process.argv[2], 0, Number(process.argv[3]));
  throw new Error('host chown to root unexpectedly succeeded');
} catch (error) {
  if (error.code !== 'EPERM' && error.code !== 'EINVAL') throw error;
  console.log(error.code);
}
JS
    rm -- "$probe" || return 1
    return "$status"
  else
    printf '%s\n' EPERM
  fi
}

if [[ $group == all || $group == libuv-tests ]]; then
  check "portable modules: no Node import or global, services as listed, loaded without Node" \
    oks 2 "$NODE" --experimental-vm-modules --no-warnings "$HERE/portable-check.mjs" "$HERE/.."
fi
if [[ $group == all || $group == libuv-tests || $group == split-image ]]; then
  check "split image at both memory widths" timeout 30 "$NODE" "$HERE/split-image.mjs"
fi

if [[ $group == all || $group == zero-length-pipe ]]; then
  check "zero-length pipe writes" timeout 30 "$NODE" "$HERE/zero-length-pipe.mjs"
fi

build_fixtures() { # fixture...
  local make_fixture=(make -j4 -C "$build/cli" WASI_FIXTURE_ARCH="wasm$W" WASI_FIXTURE_DIR="$modules" WASI_NODE="$NODE")
  local f
  selected=("$@")
  broken=()
  "${make_fixture[@]}" -k "${selected[@]/#/wasm-fixture-}" && return
  for f in "${selected[@]}"; do
    if ! "${make_fixture[@]}" "wasm-fixture-$f" > /dev/null 2>&1; then
      broken+=("$f")
      failed+=("build wasm$W $f")
    fi
  done
  [[ ${#broken[@]} != 0 ]] || failed+=("build wasm$W fixtures")
}

# A fixture's checks run when it is selected and its module was built in this run.
built() { # fixture
  [[ " ${selected[*]} " == *" $1 "* && " ${broken[*]} " != *" $1 "* ]]
}

path_checks() {
  rm -rf "$WORK/conf$W"; mkdir -p "$WORK/conf$W/box" "$WORK/conf$W/outside" "$WORK/conf$W/pbox"
  echo secret > "$WORK/conf$W/outside/secret"
  echo keep > "$WORK/conf$W/outside/sock"
  check "wasm$W t10-paths, confined to one preopen" bash -c \
    "cd '$WORK/conf$W/box' && TEST_BOX='$WORK/conf$W/box' TEST_OUTSIDE='$WORK/conf$W/outside' \
     '$NODE' '$HOST' --dir='$WORK/conf$W/box::/box' --env=TEST_BOX --env=TEST_OUTSIDE \
       '$modules/t10-paths.wasm' > ../out.txt 2>&1; s=\$?; cat ../out.txt;
     [ \$s = 0 ] && [ \$(grep -c '^ok ' ../out.txt) = 11 ] && grep -qx secret ../outside/secret &&
     grep -qx keep ../outside/sock && [ \$(ls ../outside | wc -l) = 2 ]"
  check "wasm$W t10-paths, confined, with --allow-processes" bash -c \
    "cd '$WORK/conf$W/pbox' && TEST_BOX='$WORK/conf$W/pbox' TEST_OUTSIDE='$WORK/conf$W/outside' HOME=/nowhere \
     '$NODE' '$HOST' --dir='$WORK/conf$W/pbox::/box' --allow-processes --env=TEST_BOX --env=TEST_OUTSIDE \
       --env=TEST_PROCESSES=1 '$modules/t10-paths.wasm' > ../pout.txt 2>&1; s=\$?; cat ../pout.txt;
     [ \$s = 0 ] && [ \$(grep -c '^ok ' ../pout.txt) = 3 ]"
}

signal_checks() {
  check "wasm$W t17-signals" oks 21 setsid --wait timeout 240 "$NODE" "$HOST" "$modules/t17-signals.wasm"
  check "wasm$W t17-signals, confined" oks 2 \
    setsid --wait timeout 30 "$NODE" "$HOST" --dir="$WORK/cwd$W::/work" "$modules/t17-signals.wasm" policy
  check "wasm$W t17-signals: the module's stdout read by head -n 1" setsid --wait timeout 30 bash -c \
    "'$NODE' '$HOST' '$modules/t17-signals.wasm' spam | head -n 1 > out.txt; s=\"\${PIPESTATUS[*]}\";
     cat out.txt; echo \"status \$s\"; [ \"\$s\" = '141 0' ] && [ \"\$(cat out.txt)\" = y ]"
}

[[ $group == julia || $group == repl-eof || $group == split-image || $group == zero-length-pipe ]] && widths=()
for W in "${widths[@]}"; do
  build_var=RUNTIME_BUILD$W
  build=$(cd "$START" && cd "${!build_var:?"Set $build_var to the configured wasm$W build"}" && pwd) || exit 1
  modules="$WORK/wasm$W"
  mkdir -p "$WORK/cwd$W"
  cd "$WORK/cwd$W" || exit 1

  if [[ $group == gmp-faults ]]; then
    check "wasm$W GMP faults" oks 15 "$HERE/check-gmp-faults.sh" "$W" "$build" "$WORK/gmp-faults-$W"
    continue
  fi
  case $group in
    fs) fixtures=(file-mapping fs-event-nowait) ;;
    child-output|pipe-relay|signal-exit|image-ffi) fixtures=("$group") ;;
    signals) fixtures=(t17-signals) ;;
    paths) fixtures=(t10-paths) ;;
    spawn-fds) fixtures=(t16-spawn-fds) ;;
    all|libuv-tests) fixtures=(child-output pipe-relay file-mapping fs-event-nowait t16-spawn-fds process-limits
      t1-loop t2-fs t3-tty t4-net t5-spawn t6-abi t7-module t7-two t8-modes t9-dup t10-paths
      t11-teardown t12-interrupt t13-exepath t14-suspend t15-sockets t17-signals t18-output) ;;
  esac
  build_fixtures "${fixtures[@]}"
  if built signal-exit; then
    check "wasm$W signal exit" oks 16 python3 "$HERE/signal-exit.py" \
      --cwd "$HERE/../../../base" -- "$NODE" "$HOST" "$modules/signal-exit.wasm"
  fi
  if built image-ffi; then
    check "wasm$W image foreign calls" bash -c "cd '$HERE/../../../base' &&
      '$HERE/../launcher.sh' --node '$NODE' '$HOST' --dir=/ --env=JULIA_NUM_THREADS=1 \
        '$modules/image-ffi/julia.wasm' --compile=min '$HERE/image-ffi.jl' > '$WORK/image-ffi-$W.out' 2>&1; s=\$?;
      cat '$WORK/image-ffi-$W.out'; [ \$s = 0 ] && grep -qx 'image FFI: dSFMT ($W-bit pointers)' '$WORK/image-ffi-$W.out'"
  fi
  if built child-output; then
    check "wasm$W child-output" oks 49 timeout 150 "$NODE" "$HOST" "$modules/child-output.wasm"
  fi
  if built pipe-relay; then
    check "wasm$W pipe-relay" oks 111 timeout --foreground -k 4 180 "$NODE" "$HOST" "$modules/pipe-relay.wasm"
  fi
  rm -f mapping.bin mapping-alias.bin replacement.bin watch-before watch-after
  if built file-mapping; then
    check "wasm$W file mapping" oks 4 timeout 30 "$NODE" "$HOST" "$modules/file-mapping.wasm"
    check "wasm$W file mapping exit" timeout 30 "$NODE" "$HOST" "$modules/file-mapping.wasm" exit
    check "wasm$W file mapping exit contents" oks 1 timeout 30 "$NODE" "$HOST" "$modules/file-mapping.wasm" verify-exit
    check "wasm$W file mapping exit conflict" mapping_exit_conflict "$modules/file-mapping.wasm"
  fi
  if built fs-event-nowait; then
    check "wasm$W file watch nowait" oks 2 timeout 30 "$NODE" "$HOST" "$modules/fs-event-nowait.wasm"
  fi
  if built t16-spawn-fds; then
    check "wasm$W t16-spawn-fds" oks 6 timeout 30 "$NODE" "$HOST" "$modules/t16-spawn-fds.wasm"
    check "wasm$W t16-spawn-fds with --self-spawn" oks 6 timeout 30 "$NODE" "$HOST" --self-spawn "$modules/t16-spawn-fds.wasm"
  fi
  if built process-limits; then
    check "wasm$W process-limits" oks 1 "$NODE" "$HOST" "$modules/process-limits.wasm"
  fi
  if built t1-loop; then
    check "wasm$W t1-loop" "$NODE" "$HERE/driver.mjs" "$modules/t1-loop.wasm"
  fi
  if built t2-fs; then
    check "wasm$W t2-fs" "$NODE" "$HOST" "$modules/t2-fs.wasm"
  fi
  if built t3-tty; then
    check "wasm$W t3-tty on a pty" python3 "$HERE/pty-run.py" 60 "$NODE" "$HOST" "$modules/t3-tty.wasm" tty tty
    seq 1 20000 > in.txt
    check "wasm$W t3-tty from and to files" bash -c \
      "'$NODE' '$HOST' '$modules/t3-tty.wasm' file file < in.txt > out.txt; s=\$?; cat out.txt; [ \$s = 0 ] && grep -q 'read 108894 bytes' out.txt"
    check "wasm$W t3-tty from and to pipes" bash -c \
      "set -o pipefail; seq 1 20000 | '$NODE' '$HOST' '$modules/t3-tty.wasm' pipe pipe | tee out.txt && grep -q 'read 108894 bytes' out.txt"
  fi
  if built t4-net; then
    check "wasm$W t4-net" "$NODE" "$HOST" "$modules/t4-net.wasm"
  fi
  if built t5-spawn; then
    check "wasm$W t5-spawn" timeout 30 "$NODE" "$HOST" "$modules/t5-spawn.wasm"
  fi
  if built t6-abi; then
    for mode in nowait stack capacity steal restart waiters tcpclose; do
      check "wasm$W t6-abi $mode" bash -c \
        "set -o pipefail; printf 'x\\n' | '$NODE' '$HERE/abi-driver.mjs' '$HERE/..' '$modules/t6-abi.wasm' $mode"
    done
    check "wasm$W t6-abi stdout to a pipe nobody reads yet" \
      python3 "$HERE/backpressure.py" "$NODE" "$HERE/.." "$modules/t6-abi.wasm"
  fi
  if built t7-module; then
    check "wasm$W t7-module: the host module's name is the module's" bash -c \
      "set -o pipefail; '$NODE' '$HOST' '$modules/t7-module.wasm' | tee out.txt && grep -q 'ok module name' out.txt"
  fi
  if built t7-two; then
    check "wasm$W t7-module: a module that names two host modules is refused" bash -c \
      "! '$NODE' '$HOST' '$modules/t7-two.wasm' 2> err.txt; s=\$?; cat err.txt; [ \$s = 0 ] && grep -q 'several modules' err.txt"
  fi
  if built t7-module; then
    check "wasm$W t7-module: --module-name must match the module" bash -c \
      "! '$NODE' '$HOST' --module-name=$MODULE '$modules/t7-module.wasm' 2> err.txt; s=\$?; cat err.txt; [ \$s = 0 ] && grep -q 'not \"$MODULE\"' err.txt"
  fi
  if built t8-modes; then
    chown_error=$(root_chown_error) || exit 1
    modes_env=(--env=TEST_UID --env=TEST_UMASK "--env=TEST_ROOT_CHOWN_ERROR=$chown_error")
    check "wasm$W t8-modes with startup HOME" oks 9 "$NODE" "$HOST" \
      --dir="$PWD" --env=HOME=/startup-homedir "${modes_env[@]}" "$modules/t8-modes.wasm"
    check "wasm$W t8-modes without startup HOME" oks 9 "$NODE" "$HOST" \
      --dir="$PWD" "${modes_env[@]}" "$modules/t8-modes.wasm"
  fi
  if [[ $group == all || $group == libuv-tests ]]; then
    check "wasm$W ownership round trip" oks 2 timeout 30 "$NODE" "$HERE/ownership-check.mjs" "$W"
  fi
  if built t9-dup; then
    check "wasm$W t9-dup" oks 6 "$NODE" "$HOST" "$modules/t9-dup.wasm" < /dev/null
  fi
  built t10-paths && path_checks
  if built t11-teardown; then
    for mode in exit trap; do
      check "wasm$W t11-teardown: $mode, then nothing left" bash -c \
        "timeout 30 '$NODE' '$HERE/teardown-driver.mjs' '$HERE/..' '$modules/t11-teardown.wasm' $mode \
           < <(sleep 40) > td.out 2> td.err; s=\$?; cat td.out td.err; [ \$s = 0 ] && grep -q '^ok teardown' td.out"
    done
  fi
  if built t12-interrupt; then
    IR="python3 $HERE/interrupt-run.py"
    T12="'$NODE' '$HOST' '$modules/t12-interrupt.wasm'"
    check "wasm$W t12-interrupt: SIGINT while waiting" bash -c \
      "$IR signal - 30 $T12 respond | tee out.txt && grep -q interrupted out.txt && grep -qx 'status 0' out.txt"
    check "wasm$W t12-interrupt: a second SIGINT within 1 s ends a module that ignores the first" bash -c \
      "$IR signal 0.3 30 $T12 ignore | tee out.txt && grep -q 'host: interrupted' out.txt && grep -qx 'status 130' out.txt"
    check "wasm$W t12-interrupt: SIGINTs 1.5 s apart are interrupts" bash -c \
      "$IR signal 1.5,0.3 30 $T12 ignore | tee out.txt && [ \$(grep -c 'ignored an interrupt' out.txt) = 2 ] && grep -qx 'status 130' out.txt"
    check "wasm$W t12-interrupt: SIGINT while computing ends a module that never yields" bash -c \
      "$IR signal - 30 $T12 busy | tee out.txt && grep -qx 'signal 2' out.txt"
    check "wasm$W t12-interrupt: SIGINT while computing reaches a module that yields" bash -c \
      "$IR signal - 30 $T12 yield | tee out.txt && grep -q 'interrupted while computing' out.txt && grep -qx 'status 0' out.txt"
    check "wasm$W t12-interrupt: a second SIGINT ends a yielding module that ignores the first" bash -c \
      "$IR signal 0.3 30 $T12 yieldignore | tee out.txt && grep -q 'ignored an interrupt while computing' out.txt &&
       grep -q 'host: interrupted' out.txt && grep -qx 'status 130' out.txt"
    check "wasm$W t12-interrupt: a waiting preview1 read ends with EINTR" bash -c \
      "$IR signal - 30 $T12 read | tee out.txt && grep -q 'read: EINTR' out.txt && grep -qx 'status 0' out.txt"
    check "wasm$W t12-interrupt: a waiting preview1 poll ends with EINTR" bash -c \
      "$IR signal - 30 $T12 poll | tee out.txt && grep -q 'poll: EINTR' out.txt && grep -qx 'status 0' out.txt"
    check "wasm$W t12-interrupt: a second SIGINT ends the run though nobody reads its output" bash -c \
      "$IR stalled 0.3 15 $T12 flood | tee out.txt && grep -q 'host: interrupted' out.txt && grep -qx 'status 130' out.txt"
    check "wasm$W t12-interrupt: ^C in raw mode, standard input not read, is not input" bash -c \
      "$IR char 30 $T12 raw | tee out.txt && grep -q interrupted out.txt && ! grep -q 'also input' out.txt &&
       grep -qx 'status 0' out.txt"
    check "wasm$W t12-interrupt: ^C in raw mode is data while standard input is read" bash -c \
      "$IR char 30 $T12 rawread | tee out.txt && grep -q 'read the interrupt character' out.txt && grep -qx 'status 0' out.txt"
  fi
  if built t13-exepath; then
    rm -rf "$WORK/launch$W"; mkdir -p "$WORK/launch$W/bin" "$WORK/launch$W/other"
    cp "$modules/t13-exepath.wasm" "$WORK/launch$W/bin/prog.wasm"
    ln -s "$HERE/../launcher.sh" "$WORK/launch$W/hop"
    ln -s ../hop "$WORK/launch$W/bin/prog"
    cp "$HERE/../launcher.sh" "$WORK/launch$W/other/prog"
    check "wasm$W t13-exepath: through the launcher, linked through a relative link" bash -c \
      "cd '$WORK/launch$W' && TEST_LAUNCHER='$WORK/launch$W/bin/prog' NODE='$NODE' bin/prog > out.txt 2>&1; s=\$?; cat out.txt;
       [ \$s = 0 ] && [ \$(grep -c '^ok ' out.txt) = 4 ]"
    check "wasm$W t13-exepath: through a copy of the launcher, module and loader by option" bash -c \
      "cd '$WORK/launch$W' && TEST_LAUNCHER='$WORK/launch$W/other/prog' NODE='$NODE' WASM_HOST='$HOST' \
       WASM_MODULE='$WORK/launch$W/bin/prog.wasm' other/prog > out.txt 2>&1; s=\$?; cat out.txt;
       [ \$s = 0 ] && [ \$(grep -c '^ok ' out.txt) = 4 ]"
  fi
  if built t14-suspend; then
    rm -f fifo; mkfifo fifo
    check "wasm$W t14-suspend: waiting imports from both kinds of entry" \
      oks 20 bash -c "timeout 60 '$NODE' '$HERE/suspend-driver.mjs' '$HERE/..' '$modules/t14-suspend.wasm' fifo 0<> fifo"
  fi
  if built t15-sockets; then
    check "wasm$W t15-sockets" oks 8 "$NODE" "$HOST" "$modules/t15-sockets.wasm"
  fi
  built t17-signals && signal_checks
  if built t18-output; then
    check "wasm$W t18-output" oks 9 timeout 300 "$NODE" "$HOST" "$modules/t18-output.wasm"
  fi
  if [[ $group == libuv-tests ]]; then
    check "wasm$W libuv's own tests" "$HERE/libuv-tests.sh" "$W" "$build" "$WORK/libuv-tests-$W"
  fi
  cd "$WORK"
done

JULIA_ARGS=(--startup-file=no --history-file=no)
if [[ $group == julia || $group == repl-eof ]]; then
  pty_check="Julia: Ctrl-D at the prompt after a result"
  pty_reason=
  if ! command -v python3 >/dev/null 2>&1; then
    pty_reason="Python 3 is required"
  elif ! python3 -c 'import fcntl, pty, termios; pty.openpty()' >/dev/null 2>&1; then
    pty_reason="Python 3 must be able to open a pseudo-terminal"
  fi
  if [[ -z $pty_reason ]]; then
    TERM=xterm check "$pty_check" \
      python3 "$HERE/guest-jit-repl/repl-pty.py" --eof "$INSTALL/bin/julia" "${JULIA_ARGS[@]}"
  elif [[ $group == repl-eof ]]; then
    echo "--repl-eof: $pty_reason" >&2
    exit 1
  else
    echo "---- $pty_check: skipped ($pty_reason)"
  fi
fi
if [[ $group == signal-exit && -n ${INSTALL:-} ]]; then
  check "installed Julia signal exit" oks 11 python3 "$HERE/signal-exit.py" --julia -- \
    "$INSTALL/bin/julia" "${JULIA_ARGS[@]}" "$HERE/signal-exit.jl"
fi

# julia_script STATUS LINE SCRIPT [args...]: the script exits with STATUS and, unless LINE is
# empty, prints LINE.
julia_script() {
  local want=$1 line=$2 out s; shift 2
  out=$(cd "$WORK/julia" && timeout --kill-after=5s 1800 "$INSTALL/bin/julia" "${JULIA_ARGS[@]}" "$@" 2>&1); s=$?
  printf '%s\n' "$out"
  [ "$s" = "$want" ] || { echo "status $s, expected $want"; return 1; }
  [ -z "$line" ] || printf '%s\n' "$out" | grep -qxF "$line" || { echo "no line: $line"; return 1; }
}
if [[ $group == julia || $group == stack ]]; then
  mkdir -p "$WORK/julia"
  export NODE JULIA_LOAD_PATH=@:@stdlib JULIA_DEPOT_PATH="$WORK/julia/depot" JULIA_PKG_OFFLINE=true
fi
if [[ $group == stack ]]; then
  check "Julia: recursive calls and parsing on the command and task stacks" \
    julia_script 0 "stack checks passed" "$HERE/stack-depth.jl"
fi
if [[ $group == julia ]]; then
  check "Julia: callbacks with reference fields" \
    julia_script 0 "reference callbacks passed" "$HERE/guest-jit-ffi/refstruct.jl"
  check "Julia: child standard streams" julia_script 0 "child stdio and exit passed" "$HERE/spawn-stdio.jl"
  check "Julia: child descriptors" julia_script 0 "" "$HERE/spawn-fds.jl"
  check "Julia: TCP echo with a task and a child" julia_script 0 "TCP task and child echo passed on 127.0.0.1" \
    "$HERE/sockets-julia.jl"
  check "Julia: signals" julia_script 0 "" "$HERE/signals.jl"
  check "Julia: SignalCondition as the only event source" julia_script 0 "" "$HERE/signal-watch-wait.jl"
  check "Julia: an observed SIGTERM ends the process" julia_script 143 "SIGTERM atexit status 143" \
    "$HERE/signal-watch-term.jl"
  check "Julia: file-backed Mmap" julia_script 0 "" "$HERE/mmap-wasi.jl"
  check "Julia: file events polled without busy waiting" julia_script 0 "" "$HERE/fs-event-poll.jl"
  check "Julia: C stdout after the stdio objects are dropped" julia_script 0 "" "$HERE/stdio-uninit.jl"
  check "Julia: interpreted floating-point multiply-add" \
    julia_script 0 "" --compile=no "$HERE/interpreted-fmuladd.jl"
  check "Julia: static LAPACK and sparse libraries" julia_script 0 "" "$HERE/static-linalg.jl"
  check "Julia: linked LLVM C API" julia_script 0 "" "$HERE/static-llvm.jl"
  check "Julia: LAPACK workspace for empty inputs" julia_script 0 "" "$HERE/lapack-empty-workspace.jl"
  check "Julia: loopback downloads set only options libcurl knows" python3 "$HERE/downloads.py" "$INSTALL/bin/julia"
fi

echo
if [ ${#failed[@]} -gt 0 ]; then
  printf 'FAILED: %s\n' "${failed[@]}"
  exit 1
fi
echo "all checks passed"
