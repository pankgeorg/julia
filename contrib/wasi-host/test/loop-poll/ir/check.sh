#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

# Runs the pass that polls compiled loops on wasm (src/wasm-loop-poll.cpp)
# alone on each IR case here, verifies the result and checks it with FileCheck.
#   check.sh NATIVE_BUILD SCRATCH [case.ll ...]
# NATIVE_BUILD is a native build directory of this tree (its usr/tools/llvm-config
# and libLLVM are used); FILECHECK names FileCheck (default: FileCheck on PATH).
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../../../../.." && pwd)
build=$(cd "$1" && pwd)
out=$2
shift 2
mkdir -p "$out"
cfg="$build/usr/tools/llvm-config"
filecheck=${FILECHECK:-FileCheck}
${CXX:-g++} -O1 -g $("$cfg" --cxxflags) -I"$tree/src" -I"$tree/src/support" \
    "$here/driver.cpp" "$tree/src/wasm-loop-poll.cpp" -o "$out/driver" \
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
exit $st
