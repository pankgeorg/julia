#!/bin/sh

prefix=

fail() {
    if test -n "$prefix"; then
        printf "WASI_LLVM_PREFIX '%s': " "$prefix" >&2
    fi
    printf '%s\n' "$*" >&2
    exit 1
}

valid_make_path() {
    LC_ALL=C
    case $1 in
        *[!A-Za-z0-9_./+-]*) return 1 ;;
        /*) return 0 ;;
        *) return 1 ;;
    esac
}

case $1 in
    --make-path)
        if valid_make_path "$2"; then
            printf '%s\n' "$2"
        fi
        exit 0
        ;;
    --prefix)
        prefix=$2
        valid_make_path "$prefix" ||
            fail "use an absolute path containing only letters, digits, underscores, dots, slashes, plus signs and hyphens"
        test "$3" = 0 || fail "cannot be combined with USE_SYSTEM_LLVM"
        shift 3
        set -- "$prefix/include" "$prefix/lib" "$@"
        ;;
esac

includedir=$1
libdir=$2
expected_version=$3
expected_target=$4
need_backend=$5
shift 5

for header in llvm/Config/llvm-config.h llvm/Config/abi-breaking.h llvm/Config/Targets.def \
    llvm/IR/Module.h llvm/IR/IntrinsicEnums.inc llvm-c/Core.h; do
    test -f "$includedir/$header" && test -r "$includedir/$header" ||
        fail "missing or unreadable include/$header"
done

config=$includedir/llvm/Config/llvm-config.h
version=$(awk '$1 == "#define" && $2 == "LLVM_VERSION_STRING" {gsub(/"/, "", $3); print $3}' "$config")
case $version in
    "$expected_version"|"${expected_version}jl") ;;
    *) fail "LLVM version is ${version:-unknown}; expected $expected_version" ;;
esac
target=$(awk '$1 == "#define" && $2 == "LLVM_HOST_TRIPLE" {gsub(/"/, "", $3); print $3}' "$config")
test "$target" = "$expected_target" ||
    fail "LLVM was built for ${target:-an unknown target}; expected $expected_target"
grep -Fqx "#define LLVM_DEFAULT_TARGET_TRIPLE \"$expected_target\"" "$config" ||
    fail "LLVM must use $expected_target as its default target"
if test "$need_backend" = 1 && ! grep -Fxq 'LLVM_TARGET(WebAssembly)' "$includedir/llvm/Config/Targets.def"; then
    fail "runtime code generation requires LLVM with the WebAssembly backend"
fi

for setting in LLVM_ENABLE_THREADS LLVM_ENABLE_ZLIB LLVM_ENABLE_ZSTD; do
    grep -Fxq "#define $setting 0" "$config" || fail "LLVM must be built with $setting=OFF"
done
grep -Fxq '#define LLVM_ENABLE_ABI_BREAKING_CHECKS 0' "$includedir/llvm/Config/abi-breaking.h" ||
    fail "LLVM must be built without ABI-breaking checks"
for component do
    archive=lib$component.a
    test -f "$libdir/$archive" && test -r "$libdir/$archive" && test -s "$libdir/$archive" ||
        fail "missing, unreadable, or empty lib/$archive"
done
