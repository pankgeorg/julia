#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

# Runs the pass that keeps the values live across a setjmp in memory on wasm
# (src/wasm-setjmp.cpp) alone on each IR case here, verifies the result and checks
# it with FileCheck. Then it compiles a generated function with a `try` around
# CALLS throwing calls and VALUES values live across its setjmp, with and without
# the pass, with WebAssembly's setjmp lowering, and requires the stores of the
# object to be one per value with the pass, where they are about CALLS x VALUES
# without it.
#   check.sh NATIVE_BUILD SCRATCH [case.ll ...]
# NATIVE_BUILD is a native build directory of this tree (its usr/tools/llvm-config,
# libLLVM, llc and llvm-objdump are used, or LLVM_CONFIG names the llvm-config of a
# build with a system LLVM); FILECHECK names FileCheck (default: FileCheck on PATH).
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../../../.." && pwd)
build=$(cd "$1" && pwd)
out=$2
shift 2
mkdir -p "$out"
cfg=${LLVM_CONFIG:-"$build/usr/tools/llvm-config"}
bindir=$("$cfg" --bindir)
filecheck=${FILECHECK:-FileCheck}
${CXX:-g++} -O1 -g $("$cfg" --cxxflags) -I"$tree/src" -I"$tree/src/support" \
    "$here/driver.cpp" "$tree/src/wasm-setjmp.cpp" -o "$out/driver" \
    $("$cfg" --ldflags) -Wl,-rpath,"$("$cfg" --libdir)" $("$cfg" --libs) || exit 2
cases=("$@")
[[ ${#cases[@]} -eq 0 ]] && cases=("$here"/*.ll)
st=0
for c in "${cases[@]}"; do
    name=$(basename "$c" .ll)
    if "$out/driver" "$c" > "$out/$name.out.ll" 2> "$out/$name.err" &&
       "$filecheck" --input-file="$out/$name.out.ll" "$c" 2>> "$out/$name.err"; then
        echo "PASS $name"
    else
        echo "FAIL $name"
        sed 's/^/    /' "$out/$name.err" | head -20
        st=1
    fi
done

values=20 calls=50
python3 - "$values" "$calls" > "$out/try.ll" <<'PY'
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
stores() {
    "$bindir/llc" -O2 -mtriple=wasm64-unknown-wasip1 -mattr=+exception-handling,+tail-call -wasm-enable-sjlj \
        -wasm-use-legacy-eh=false -filetype=obj "$1" -o "$1.o" &&
    "$bindir/llvm-objdump" -d "$1.o" | grep -c 'i64\.store'
}
"$out/driver" "$out/try.ll" > "$out/try.out.ll" || st=1
without=$(stores "$out/try.ll") with=$(stores "$out/try.out.ll")
# with the pass: the frame stores of the input, and one store per value.
if [[ $with -le $((2 * values)) && $without -ge $((values * calls / 2)) ]]; then
    echo "PASS stores: $without without the pass, $with with it ($values values, $calls calls)"
else
    echo "FAIL stores: $without without the pass, $with with it ($values values, $calls calls)"
    st=1
fi
exit $st
