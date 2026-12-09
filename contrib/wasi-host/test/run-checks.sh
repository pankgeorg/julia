#!/bin/bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
#
# Builds the C checks of the WASI host and libuv backend for wasm32 and wasm64,
# runs each under Node, and exits non-zero if any fails.
#
#   run-checks.sh [--libuv-tests | --spawn-fds | --fs | --child-output | --pipe-relay | --signal-exit | --gmp-faults] WORKDIR
#
# Environment:
#   CC          clang that targets wasm32/wasm64-wasip1
#   CFLAGS      compile flags (sysroot, exception handling, WASI emulations)
#   LDFLAGS     link flags;  LIBS: libraries after libuv
#   NODE        Node 24 or later (JSPI)
#   LIBUV_SRC   libuv source with the WASI backend (for uv.h and its tests)
#   LIBUV32, LIBUV64       libuv.a built for each width
#   RUNTIME32, RUNTIME64   runtime sys.static.o built for each width
# For --signal-exit and --gmp-faults:
#   WASI_TOOLCHAIN_BINDIR, WASI_SYSROOT   toolchain used by the runtime builds
#   RUNTIME_BUILD32, RUNTIME_BUILD64     configured runtime build directories
#   SIGNAL_EXIT_JULIA    optional stand-in Julia command for the Julia fixture
#   SIGNAL_EXIT_BASE_OVERLAY  optional source methods missing from the stand-in image
# WORKDIR receives the modules, a scratch directory and the libuv test results.

set -u
LIBUV_TESTS=0
SPAWN_FDS_ONLY=0
FS_ONLY=0
CHILD_OUTPUT_ONLY=0
PIPE_RELAY_ONLY=0
SIGNAL_EXIT_ONLY=0
GMP_FAULTS_ONLY=0
if [ "${1:-}" = "--libuv-tests" ]; then LIBUV_TESTS=1; shift; fi
if [ "${1:-}" = "--spawn-fds" ]; then SPAWN_FDS_ONLY=1; shift; fi
if [ "${1:-}" = "--fs" ]; then FS_ONLY=1; shift; fi
if [ "${1:-}" = "--child-output" ]; then CHILD_OUTPUT_ONLY=1; shift; fi
if [ "${1:-}" = "--pipe-relay" ]; then PIPE_RELAY_ONLY=1; shift; fi
if [ "${1:-}" = "--signal-exit" ]; then SIGNAL_EXIT_ONLY=1; shift; fi
if [ "${1:-}" = "--gmp-faults" ]; then GMP_FAULTS_ONLY=1; shift; fi
WORK=$(mkdir -p "$1" && cd "$1" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
HOST="$HERE/../run.mjs"
export W3_NODE="$NODE" W3_HOST="$HOST"
# The runtime's host import module, as deps/libuv.mk reads it.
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

if [ "$SIGNAL_EXIT_ONLY" = 1 ]; then
  for W in 32 64; do
    runtime_build=RUNTIME_BUILD$W
    dir="$WORK/signal-exit-$W"
    if "$HERE/build-signal-watch.sh" "$W" "${!runtime_build}" "$dir" exit; then
      check "wasm$W signal exit" oks 16 python3 "$HERE/signal-exit.py" \
        --cwd "$HERE/../../../base" -- "$NODE" "$HOST" "$dir/signal-exit.wasm"
    else
      failed+=("build signal-exit-$W")
    fi
  done
  if [ -n "${SIGNAL_EXIT_JULIA:-}" ]; then
    check "scaffolded Julia signal exit" oks 11 python3 "$HERE/signal-exit.py" --julia -- \
      "$SIGNAL_EXIT_JULIA" --startup-file=no --history-file=no --compile=min \
      --compiled-modules=existing --pkgimages=existing --threads=1,0 "$HERE/signal-exit.jl"
  fi
  if [ "${#failed[@]}" -ne 0 ]; then
    printf 'FAILED: %s\n' "${failed[@]}"
    exit 1
  fi
  exit 0
fi

if [ "$GMP_FAULTS_ONLY" = 1 ]; then
  for W in 32 64; do
    runtime_build=RUNTIME_BUILD$W
    check "wasm$W GMP faults" oks 14 "$HERE/check-gmp-faults.sh" "$W" "${!runtime_build}" "$WORK/gmp-faults-$W"
  done
  exit "${#failed[@]}"
fi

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

if [ "$SPAWN_FDS_ONLY" = 0 ] && [ "$FS_ONLY" = 0 ] && [ "$CHILD_OUTPUT_ONLY" = 0 ] && [ "$PIPE_RELAY_ONLY" = 0 ]; then
  check "portable modules: no Node import or global, services as listed, loaded without Node" \
    oks 2 "$NODE" --experimental-vm-modules --no-warnings "$HERE/portable-check.mjs" "$HERE/.."
fi

# Checks that call the host interface directly include libuv's wasi-host.h.
HOSTINC=(-I"$LIBUV_SRC/src/unix" "-DUV_WASI_HOST_MODULE=\"$MODULE\"")

for W in 32 64; do
  lib=LIBUV$W; lib=${!lib}
  mkdir -p "$WORK/cwd$W"
  cd "$WORK/cwd$W"
  if [ "$SPAWN_FDS_ONLY" = 0 ] && [ "$FS_ONLY" = 0 ] && [ "$PIPE_RELAY_ONLY" = 0 ]; then
    t=child-output
    if $CC --target=wasm$W-wasip1 $CFLAGS -I"$LIBUV_SRC/include" "$HERE/$t.c" \
        -o "$WORK/$t-$W.wasm" "$lib" $LDFLAGS -Wl,--export=__stack_pointer $LIBS; then
      check "wasm$W $t" oks 49 timeout 150 "$NODE" "$HOST" "$WORK/$t-$W.wasm"
    else
      failed+=("build $t-$W")
    fi
  fi
  if [ "$CHILD_OUTPUT_ONLY" = 1 ]; then continue; fi
  if [ "$SPAWN_FDS_ONLY" = 0 ] && [ "$FS_ONLY" = 0 ]; then
    t=pipe-relay
    if $CC --target=wasm$W-wasip1 $CFLAGS -I"$LIBUV_SRC/include" "$HERE/$t.c" \
        -o "$WORK/$t-$W.wasm" "$lib" $LDFLAGS -Wl,--export=__stack_pointer $LIBS; then
      check "wasm$W $t" oks 111 timeout --foreground -k 4 180 "$NODE" "$HOST" "$WORK/$t-$W.wasm"
    else
      failed+=("build $t-$W")
    fi
  fi
  if [ "$PIPE_RELAY_ONLY" = 1 ]; then continue; fi
  if [ "$SPAWN_FDS_ONLY" = 0 ]; then
    tree=$(cd "$HERE/../../.." && pwd)
    rm -f mapping.bin mapping-alias.bin replacement.bin
    if $CC --target=wasm$W-wasip1 $CFLAGS -I"$LIBUV_SRC/include" \
        "$HERE/file-mapping.c" "$tree/src/wasi-mmap.c" -o "$WORK/file-mapping-$W.wasm" \
        "$lib" $LDFLAGS "-Wl,@$tree/contrib/wasi-link-flags.rsp" \
        -Wl,--export=__stack_pointer,--max-memory=67108864 $LIBS; then
      check "wasm$W file mapping" oks 4 timeout 30 "$NODE" "$HOST" "$WORK/file-mapping-$W.wasm"
      check "wasm$W file mapping exit" timeout 30 "$NODE" "$HOST" "$WORK/file-mapping-$W.wasm" exit
      check "wasm$W file mapping exit contents" oks 1 timeout 30 "$NODE" "$HOST" "$WORK/file-mapping-$W.wasm" verify-exit
      check "wasm$W file mapping exit conflict" mapping_exit_conflict "$WORK/file-mapping-$W.wasm"
    else
      failed+=("build file-mapping-$W")
    fi
    if $CC --target=wasm$W-wasip1 $CFLAGS -I"$LIBUV_SRC/include" "${HOSTINC[@]}" "$HERE/fs-event-nowait.c" \
        -o "$WORK/fs-event-nowait-$W.wasm" "$lib" $LDFLAGS -Wl,--export=__stack_pointer $LIBS; then
      rm -f watch-before watch-after
      check "wasm$W file watch nowait" oks 2 timeout 30 "$NODE" "$HOST" "$WORK/fs-event-nowait-$W.wasm"
    else
      failed+=("build fs-event-nowait-$W")
    fi
  fi
  if [ "$FS_ONLY" = 1 ]; then continue; fi
  t=t16-spawn-fds
  if $CC --target=wasm$W-wasip1 $CFLAGS -I"$LIBUV_SRC/include" "$HERE/$t.c" \
      -o "$WORK/$t-$W.wasm" "$lib" $LDFLAGS -Wl,--export=__stack_pointer $LIBS; then
    check "wasm$W $t" oks 6 timeout 30 "$NODE" "$HOST" "$WORK/$t-$W.wasm"
    check "wasm$W $t with --self-spawn" oks 6 timeout 30 "$NODE" "$HOST" --self-spawn "$WORK/$t-$W.wasm"
  else
    failed+=("build $t-$W")
  fi
  if [ "$SPAWN_FDS_ONLY" = 1 ]; then continue; fi
  runtime=RUNTIME$W; runtime=${!runtime}
  if $CC --target=wasm$W-wasip1 $CFLAGS "$HERE/process-limits.c" "$runtime" \
      -o "$WORK/process-limits-$W.wasm" $LDFLAGS -Wl,--export=__stack_pointer $LIBS; then
    check "wasm$W process-limits" oks 1 "$NODE" "$HOST" "$WORK/process-limits-$W.wasm"
  else
    failed+=("build process-limits-$W")
  fi
  for t in t1-loop t2-fs t3-tty t4-net t5-spawn t8-modes t9-dup t10-paths t11-teardown \
           t12-interrupt t13-exepath t14-suspend t15-sockets t17-signals t18-output; do
    table=()
    if [ "$t" = t8-modes ]; then table=(-Wl,--export-table); fi
    $CC --target=wasm$W-wasip1 $CFLAGS -I"$LIBUV_SRC/include" "${HOSTINC[@]}" "$HERE/$t.c" \
      -o "$WORK/$t-$W.wasm" "$lib" $LDFLAGS -Wl,--export=__stack_pointer "${table[@]}" $LIBS || failed+=("build $t-$W")
  done
  $CC --target=wasm$W-wasip1 $CFLAGS -I"$LIBUV_SRC/include" "$HERE/t6-abi.c" -o "$WORK/t6-abi-$W.wasm" \
    "$lib" $LDFLAGS -Wl,--export=__stack_pointer $LIBS || failed+=("build t6-abi-$W")
  $CC --target=wasm$W-wasip1 $CFLAGS "$HERE/t7-module.c" -o "$WORK/t7-module-$W.wasm" \
    $LDFLAGS $LIBS || failed+=("build t7-module-$W")
  $CC --target=wasm$W-wasip1 $CFLAGS -DSECOND_MODULE='"third_host"' "$HERE/t7-module.c" \
    -o "$WORK/t7-two-$W.wasm" $LDFLAGS $LIBS || failed+=("build t7-two-$W")
  mkdir -p "$WORK/cwd$W"
  cd "$WORK/cwd$W"
  check "wasm$W t1-loop" "$NODE" "$HERE/driver.mjs" "$WORK/t1-loop-$W.wasm"
  check "wasm$W t2-fs" "$NODE" "$HOST" "$WORK/t2-fs-$W.wasm"
  check "wasm$W t3-tty on a pty" python3 "$HERE/pty-run.py" 60 "$NODE" "$HOST" "$WORK/t3-tty-$W.wasm" tty tty
  seq 1 20000 > in.txt
  check "wasm$W t3-tty from and to files" bash -c \
    "'$NODE' '$HOST' '$WORK/t3-tty-$W.wasm' file file < in.txt > out.txt; s=\$?; cat out.txt; [ \$s = 0 ] && grep -q 'read 108894 bytes' out.txt"
  check "wasm$W t3-tty from and to pipes" bash -c \
    "set -o pipefail; seq 1 20000 | '$NODE' '$HOST' '$WORK/t3-tty-$W.wasm' pipe pipe | tee out.txt && grep -q 'read 108894 bytes' out.txt"
  check "wasm$W t4-net" "$NODE" "$HOST" "$WORK/t4-net-$W.wasm"
  check "wasm$W t5-spawn" timeout 30 "$NODE" "$HOST" "$WORK/t5-spawn-$W.wasm"
  for mode in nowait stack capacity steal restart waiters tcpclose; do
    check "wasm$W t6-abi $mode" bash -c \
      "set -o pipefail; printf 'x\\n' | '$NODE' '$HERE/abi-driver.mjs' '$HERE/..' '$WORK/t6-abi-$W.wasm' $mode"
  done
  check "wasm$W t6-abi stdout to a pipe nobody reads yet" \
    python3 "$HERE/backpressure.py" "$NODE" "$HERE/.." "$WORK/t6-abi-$W.wasm"
  check "wasm$W t7-module: the host module's name is the module's" bash -c \
    "set -o pipefail; '$NODE' '$HOST' '$WORK/t7-module-$W.wasm' | tee out.txt && grep -q 'ok module name' out.txt"
  check "wasm$W t7-module: a module that names two host modules is refused" bash -c \
    "! '$NODE' '$HOST' '$WORK/t7-two-$W.wasm' 2> err.txt; s=\$?; cat err.txt; [ \$s = 0 ] && grep -q 'several modules' err.txt"
  check "wasm$W t7-module: --module-name must match the module" bash -c \
    "! '$NODE' '$HOST' --module-name=$MODULE '$WORK/t7-module-$W.wasm' 2> err.txt; s=\$?; cat err.txt; [ \$s = 0 ] && grep -q 'not \"$MODULE\"' err.txt"
  check "wasm$W t8-modes with startup HOME" oks 9 "$NODE" "$HOST" \
    --dir="$PWD" --env=HOME=/startup-homedir --env=TEST_UID --env=TEST_UMASK "$WORK/t8-modes-$W.wasm"
  check "wasm$W t8-modes without startup HOME" oks 9 "$NODE" "$HOST" \
    --dir="$PWD" --env=TEST_UID --env=TEST_UMASK "$WORK/t8-modes-$W.wasm"
  check "wasm$W ownership round trip" oks 2 timeout 30 "$NODE" "$HERE/ownership-check.mjs" "$W"
  check "wasm$W t9-dup" oks 6 "$NODE" "$HOST" "$WORK/t9-dup-$W.wasm" < /dev/null
  rm -rf "$WORK/conf$W"; mkdir -p "$WORK/conf$W/box" "$WORK/conf$W/outside" "$WORK/conf$W/pbox"
  echo secret > "$WORK/conf$W/outside/secret"
  echo keep > "$WORK/conf$W/outside/sock"
  check "wasm$W t10-paths, confined to one preopen" bash -c \
    "cd '$WORK/conf$W/box' && TEST_BOX='$WORK/conf$W/box' TEST_OUTSIDE='$WORK/conf$W/outside' \
     '$NODE' '$HOST' --dir='$WORK/conf$W/box::/box' --env=TEST_BOX --env=TEST_OUTSIDE \
       '$WORK/t10-paths-$W.wasm' > ../out.txt 2>&1; s=\$?; cat ../out.txt;
     [ \$s = 0 ] && [ \$(grep -c '^ok ' ../out.txt) = 9 ] && grep -qx secret ../outside/secret &&
     grep -qx keep ../outside/sock && [ \$(ls ../outside | wc -l) = 2 ]"
  check "wasm$W t10-paths, confined, with --allow-processes" bash -c \
    "cd '$WORK/conf$W/pbox' && TEST_BOX='$WORK/conf$W/pbox' TEST_OUTSIDE='$WORK/conf$W/outside' HOME=/nowhere \
     '$NODE' '$HOST' --dir='$WORK/conf$W/pbox::/box' --allow-processes --env=TEST_BOX --env=TEST_OUTSIDE \
       --env=TEST_PROCESSES=1 '$WORK/t10-paths-$W.wasm' > ../pout.txt 2>&1; s=\$?; cat ../pout.txt;
     [ \$s = 0 ] && [ \$(grep -c '^ok ' ../pout.txt) = 2 ]"
  for mode in exit trap; do
    check "wasm$W t11-teardown: $mode, then nothing left" bash -c \
      "timeout 30 '$NODE' '$HERE/teardown-driver.mjs' '$HERE/..' '$WORK/t11-teardown-$W.wasm' $mode \
         < <(sleep 40) > td.out 2> td.err; s=\$?; cat td.out td.err; [ \$s = 0 ] && grep -q '^ok teardown' td.out"
  done
  IR="python3 $HERE/interrupt-run.py"
  T12="'$NODE' '$HOST' '$WORK/t12-interrupt-$W.wasm'"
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
  rm -rf "$WORK/launch$W"; mkdir -p "$WORK/launch$W/bin" "$WORK/launch$W/other"
  cp "$WORK/t13-exepath-$W.wasm" "$WORK/launch$W/bin/prog.wasm"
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
  rm -f fifo; mkfifo fifo
  check "wasm$W t14-suspend: waiting imports from both kinds of entry" \
    oks 20 bash -c "timeout 60 '$NODE' '$HERE/suspend-driver.mjs' '$HERE/..' '$WORK/t14-suspend-$W.wasm' fifo 0<> fifo"
  check "wasm$W t15-sockets" oks 8 "$NODE" "$HOST" "$WORK/t15-sockets-$W.wasm"
  check "wasm$W t17-signals" oks 21 timeout 240 "$NODE" "$HOST" "$WORK/t17-signals-$W.wasm"
  check "wasm$W t17-signals, confined" oks 2 \
    timeout 30 "$NODE" "$HOST" --dir="$WORK/cwd$W::/work" "$WORK/t17-signals-$W.wasm" policy
  check "wasm$W t18-output" oks 9 timeout 300 "$NODE" "$HOST" "$WORK/t18-output-$W.wasm"
  check "wasm$W t17-signals: the module's stdout read by head -n 1" timeout 30 bash -c \
    "'$NODE' '$HOST' '$WORK/t17-signals-$W.wasm' spam | head -n 1 > out.txt; s=\"\${PIPESTATUS[*]}\";
     cat out.txt; echo \"status \$s\"; [ \"\$s\" = '141 0' ] && [ \"\$(cat out.txt)\" = y ]"
  if [ $LIBUV_TESTS = 1 ]; then
    check "wasm$W libuv's own tests" "$HERE/libuv-tests.sh" $W "$LIBUV_SRC" "$lib" "$WORK/libuv-tests-$W"
  fi
  cd "$WORK"
done

echo
if [ ${#failed[@]} -gt 0 ]; then
  printf 'FAILED: %s\n' "${failed[@]}"
  exit 1
fi
echo "all checks passed"
