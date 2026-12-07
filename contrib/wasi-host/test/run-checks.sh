#!/bin/bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
#
# Builds the C checks of the WASI host and libuv backend for wasm64 and wasm32,
# runs each under Node, and exits non-zero if any fails.
#
#   run-checks.sh [--libuv-tests] WORKDIR
#
# Environment:
#   CC          clang that targets wasm32/wasm64-wasip1
#   CFLAGS      compile flags (sysroot, exception handling, WASI emulations)
#   LDFLAGS     link flags;  LIBS: libraries after libuv
#   NODE        Node 24 or later (JSPI)
#   LIBUV_SRC   libuv source with the WASI backend (for uv.h and its tests)
#   LIBUV32, LIBUV64   libuv.a built for each width
# WORKDIR receives the modules, a scratch directory and the libuv test results.

set -u
LIBUV_TESTS=0
if [ "${1:-}" = "--libuv-tests" ]; then LIBUV_TESTS=1; shift; fi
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

for W in 64 32; do
  lib=LIBUV$W; lib=${!lib}
  for t in t1-loop t2-fs t3-tty t4-net t5-spawn; do
    $CC --target=wasm$W-wasip1 $CFLAGS -I"$LIBUV_SRC/include" "$HERE/$t.c" -o "$WORK/$t-$W.wasm" \
      "$lib" $LDFLAGS $LIBS || failed+=("build $t-$W")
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
  check "wasm$W t5-spawn" "$NODE" "$HOST" "$WORK/t5-spawn-$W.wasm"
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
