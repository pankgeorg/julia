#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

# Runs the pass that keeps the values live across a setjmp in memory on wasm
# (src/wasm-setjmp.cpp) alone on each IR case here, verifies the result and checks
# it with FileCheck. Then it compiles generated functions with a `try` and many
# throwing calls, with and without the pass, with WebAssembly's setjmp lowering, and
# counts the pointer-width stores of each object:
# - try: VALUES values defined before the setjmp and read in the catch, CALLS calls;
#   one store per value with the pass, about CALLS x VALUES without it;
# - phis: CALLS calls, then PHIS PHIs after the setjmp, each joining the results of
#   two calls that end its incoming blocks; no store for them with the pass, at
#   least PHIS x CALLS without it, or without the pass's copies of PHI operands.
#   check.sh NATIVE_BUILD SCRATCH [case.ll ...]
# NATIVE_BUILD is a native build directory of this tree (its usr/tools/llvm-config,
# libLLVM, llc and llvm-objdump are used), or `-` when LLVM_CONFIG names the
# llvm-config of an LLVM with the same major version as the tree's; FILECHECK names
# FileCheck (default: FileCheck on PATH); CXX the host C++ compiler (default g++).
# WIDTH=32 runs every case at wasm32 instead of wasm64.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../../../.." && pwd)
if [[ $# -lt 2 || ( $1 == - && -z ${LLVM_CONFIG:-} ) ]]; then
    echo "usage: [LLVM_CONFIG=...] [WIDTH=32|64] $0 NATIVE_BUILD|- SCRATCH [case.ll ...]" >&2
    exit 2
fi
if [[ $1 == - ]]; then
    cfg=$LLVM_CONFIG
else
    cfg=${LLVM_CONFIG:-"$(cd "$1" && pwd)/usr/tools/llvm-config"}
fi
out=$2
shift 2
width=${WIDTH:-64}
[[ $width == 32 || $width == 64 ]] || { echo "WIDTH must be 32 or 64" >&2; exit 2; }
mkdir -p "$out"
out=$(cd "$out" && pwd)
bindir=$("$cfg" --bindir)
filecheck=${FILECHECK:-FileCheck}
${CXX:-g++} -O1 -g $("$cfg" --cxxflags) -I"$tree/src" -I"$tree/src/support" \
    "$here/driver.cpp" "$tree/src/wasm-setjmp.cpp" -o "$out/driver" \
    $("$cfg" --ldflags) -Wl,-rpath,"$("$cfg" --libdir)" $("$cfg" --libs) || exit 2
# The cases are written for wasm64; at wasm32 only their pointer width and triple change.
at_width() {
    if [[ $width == 64 ]]; then cat "$1"; else sed -e 's/-p:64:64-/-p:32:32-/' -e 's/"wasm64-/"wasm32-/' "$1"; fi
}
cases=("$@")
[[ ${#cases[@]} -eq 0 ]] && cases=("$here"/*.ll)
st=0
for c in "${cases[@]}"; do
    name=$(basename "$c" .ll)
    at_width "$c" > "$out/$name.in.ll"
    if "$out/driver" "$out/$name.in.ll" > "$out/$name.out.ll" 2> "$out/$name.err" &&
       "$filecheck" --input-file="$out/$name.out.ll" "$c" 2>> "$out/$name.err"; then
        echo "PASS $name (wasm$width)"
    else
        echo "FAIL $name (wasm$width)"
        sed 's/^/    /' "$out/$name.err" | head -20
        st=1
    fi
done

values=20 calls=50 phis=20
python3 - "$values" "$calls" > "$out/try.in.ll" <<'PY'
import sys
n, k = int(sys.argv[1]), int(sys.argv[2])
print('target datalayout = "e-m:e-p:64:64-i64:64-i128:128-n32:64-S128"')
print('target triple = "wasm64-unknown-wasip1"')
print('declare i32 @setjmp(ptr) returns_twice\ndeclare ptr @f(ptr)\ndeclare void @use(ptr)\ndeclare void @raise() noreturn')
print('define void @try(ptr %arg) "target-features"="+exception-handling,+tail-call" {\ntop:')
print(f'  %frame = alloca [{n + 2} x ptr], align 16\n  %eh = alloca [40 x i64], align 16')
for i in range(n):
    print(f'  %s{i} = getelementptr inbounds ptr, ptr %frame, i64 {i + 2}\n  %v{i} = call ptr @f(ptr %arg)\n  store ptr %v{i}, ptr %s{i}')
print('  %sj = call i32 @setjmp(ptr %eh) returns_twice\n  %z = icmp eq i32 %sj, 0\n  br i1 %z, label %try, label %catch\ntry:')
for j in range(k):
    print(f'  %c{j} = call ptr @f(ptr %v{j % n})\n  %t{j} = icmp eq ptr %c{j}, null\n  br i1 %t{j}, label %e{j}, label %o{j}')
    print(f'e{j}:\n  call void @raise()\n  unreachable\no{j}:')
print('  br label %done\ncatch:')
for i in range(n):
    print(f'  call void @use(ptr %v{i})\n  call void @use(ptr %s{i})')
print('  br label %done\ndone:\n  ret void\n}')
PY
python3 - "$phis" "$calls" > "$out/phis.in.ll" <<'PY'
import sys
n, k = int(sys.argv[1]), int(sys.argv[2])
print('target datalayout = "e-m:e-p:64:64-i64:64-i128:128-n32:64-S128"')
print('target triple = "wasm64-unknown-wasip1"')
print('declare i32 @setjmp(ptr) returns_twice\ndeclare ptr @f(ptr)\ndeclare void @use(ptr)\ndeclare void @raise() noreturn')
print('define void @phis(ptr %arg, i1 %c) "target-features"="+exception-handling,+tail-call" {\ntop:')
print('  %eh = alloca [40 x i64], align 16')
print('  %sj = call i32 @setjmp(ptr %eh) returns_twice\n  %z = icmp eq i32 %sj, 0\n  br i1 %z, label %try, label %catch\ntry:')
for j in range(k):
    print(f'  %c{j} = call ptr @f(ptr %arg)\n  %t{j} = icmp eq ptr %c{j}, null\n  br i1 %t{j}, label %e{j}, label %o{j}')
    print(f'e{j}:\n  call void @raise()\n  unreachable\no{j}:')
for i in range(n):
    print(f'  br i1 %c, label %a{i}, label %b{i}')
    for side in 'ab':
        print(f'{side}{i}:\n  %{side}{i}v = call ptr @f(ptr %arg)\n  br label %j{i}')
    print(f'j{i}:\n  %r{i} = phi ptr [ %a{i}v, %a{i} ], [ %b{i}v, %b{i} ]\n  call void @use(ptr %r{i})')
print('  br label %done\ncatch:\n  br label %done\ndone:\n  ret void\n}')
PY
# Prints the count, or nothing and fails when the object cannot be built or read.
stores() {
    rm -f "$1.o" "$1.dis"
    "$bindir/llc" -O2 -mtriple=wasm$width-unknown-wasip1 -mattr=+exception-handling,+tail-call -wasm-enable-sjlj \
        -wasm-use-legacy-eh=false -filetype=obj "$1" -o "$1.o" &&
    "$bindir/llvm-objdump" -d "$1.o" > "$1.dis" || return 1
    grep -c "i$width\\.store" "$1.dis" || true
}
count() { # name n_with_at_most n_without_at_least description
    at_width "$out/$1.in.ll" > "$out/$1.ll"
    "$out/driver" "$out/$1.ll" > "$out/$1.out.ll" || st=1
    local without with
    without=$(stores "$out/$1.ll") || without=
    with=$(stores "$out/$1.out.ll") || with=
    if [[ $with =~ ^[0-9]+$ && $without =~ ^[0-9]+$ && $with -le $2 && $without -ge $3 ]]; then
        echo "PASS $1 stores (wasm$width): $without without the pass, $with with it ($4)"
    else
        echo "FAIL $1 stores (wasm$width): ${without:-no count} without the pass, ${with:-no count} with it ($4)"
        st=1
    fi
}
# The frame stores of the input and one store per value.
count try $((2 * values)) $((values * calls / 2)) "$values values, $calls calls"
# No store per PHI operand: the PHIs keep their values in locals.
count phis $((phis / 2)) $((phis * calls)) "$phis PHIs of call results, $((calls + 2 * phis)) calls"
exit $st
