#!/bin/bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
#
# Checks contrib/check-wasm-locals.py on modules with one function over its bound:
# from an audited archive it fails the check; from a Julia object, from no input given,
# or in a module without names it warns and the check passes.
#
#   check-locals.sh WORKDIR
#
# Environment: CC (clang for the WASI target, with its flags), NM (llvm-nm), PYTHON.

set -u
WORK=$(mkdir -p "$1" && cd "$1" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
CHECK="$HERE/../../check-wasm-locals.py"
AR=${AR:-$(dirname "$NM")/llvm-ar}
failed=0

# Unoptimized, each short-circuit result crosses blocks in locals of its own: about 1,600.
wide() { # name file
  { printf 'long %s(long x) {\n  long s = 0;\n' "$1"
    for i in $(seq 1 400); do printf '  s += (x > %d && x < s);\n' "$i"; done
    printf '  return s;\n}\n'
  } > "$2"
}
wide c_wide "$WORK/c.c"
wide julia_wide_0 "$WORK/julia.c"
printf 'long small(long x) { return x + 1; }\n' > "$WORK/small.c"
for f in c julia small; do
  $CC -O0 -c "$WORK/$f.c" -o "$WORK/$f.o" || exit 1
done
rm -f "$WORK/libc_wide.a" && "$AR" rcs "$WORK/libc_wide.a" "$WORK/c.o" || exit 1
link() { # output objects... (each exported function is kept)
  local out=$1; shift
  $CC -nostdlib -Wl,--no-entry -Wl,--export=c_wide,--export=julia_wide_0,--allow-undefined "$@" -o "$out"
}
link "$WORK/both.wasm" "$WORK/c.o" "$WORK/julia.o" || exit 1
link "$WORK/julia.wasm" "$WORK/julia.o" "$WORK/small.o" || exit 1
link "$WORK/stripped.wasm" -Wl,--strip-all "$WORK/c.o" "$WORK/small.o" || exit 1

expect() { # name status pattern command...
  local name=$1 want=$2 pattern=$3 out status; shift 3
  out=$("$@" 2>&1); status=$?
  printf '%s\n' "$out"
  if [ "$status" = "$want" ] && printf '%s\n' "$out" | grep -q -- "$pattern"; then
    echo "ok $name"
  else
    echo "FAILED $name (status $status, expected $want and /$pattern/)"; failed=1
  fi
}
args=(--nm="$NM" --audited="$WORK/libc_wide.a" --julia="$WORK/julia.o")
expect "audited C over the bound fails" 1 'error: .*(c_wide, audited C) declares' \
  "$PYTHON" "$CHECK" "${args[@]}" "$WORK/both.wasm"
expect "Julia-emitted over the bound warns beside a failure" 1 'warning: .*(julia_wide_0, emitted by Julia)' \
  "$PYTHON" "$CHECK" "${args[@]}" "$WORK/both.wasm"
expect "Julia-emitted over the bound warns and passes" 0 'warning: .*(julia_wide_0, emitted by Julia)' \
  "$PYTHON" "$CHECK" "${args[@]}" "$WORK/julia.wasm"
expect "a source not given warns and passes" 0 'warning: .*(c_wide, source unknown)' \
  "$PYTHON" "$CHECK" --nm="$NM" "$WORK/both.wasm"
expect "an unnamed function warns and passes" 0 'warning: .*(unnamed, source unknown)' \
  "$PYTHON" "$CHECK" "${args[@]}" "$WORK/stripped.wasm"
expect "a raised bound passes" 0 '' \
  "$PYTHON" "$CHECK" "${args[@]}" --max-locals=100000 "$WORK/both.wasm"
printf 'not a module' > "$WORK/bad.wasm"
expect "an unreadable module fails" 1 'cannot read the function bodies' \
  "$PYTHON" "$CHECK" "${args[@]}" "$WORK/bad.wasm"
exit $failed
