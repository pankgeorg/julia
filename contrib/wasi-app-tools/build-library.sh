#!/bin/bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
set -eu
spec=$(cd "$(dirname "$0")" && pwd)
name=$1
src=$(cd "$2" && pwd)
arch=$3
cc=(clang --target="$arch-wasip1" --sysroot="$4" -O3 -fPIC -DNDEBUG
    -mexception-handling -mtail-call -mllvm -wasm-enable-sjlj -mllvm -wasm-use-legacy-eh=false)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
case $name in
    libgmp|libmpfr)
        options=(--host="$arch-wasip1" --build="$(gcc -dumpmachine)" --disable-shared --enable-static
                 CC="${cc[*]} -std=gnu11" AR=llvm-ar RANLIB=llvm-ranlib NM=llvm-nm)
        if [[ $name == libgmp ]]; then
            options+=(--disable-cxx --disable-assembly --disable-fat CC_FOR_BUILD=gcc
                      CFLAGS="-O2 -fPIC -D_WASI_EMULATED_SIGNAL" LIBS=-lwasi-emulated-signal)
        else
            bash "$spec/unpack-library.sh" libgmp "$work/gmp"
            (cd "$work/gmp" && ./configure "${options[@]}" --prefix="$work/prefix" \
                --disable-cxx --disable-assembly --disable-fat CC_FOR_BUILD=gcc \
                CFLAGS="-O2 -fPIC -D_WASI_EMULATED_SIGNAL" LIBS=-lwasi-emulated-signal && make -j4 install)
            options+=(--enable-thread-safe --disable-float128 --disable-decimal-float
                      --with-gmp="$work/prefix" CFLAGS="-O2 -fPIC")
        fi
        (cd "$work" && "$src/configure" "${options[@]}" && make -j4)
        ;;
    libbtf|libklu|libldl)
        project=${name#lib}
        project=${project^^}
        cc+=(-std=gnu11 -DNCHOLMOD -D_WASI_EMULATED_SIGNAL -D_WASI_EMULATED_PROCESS_CLOCKS
             -I"$src/$project/Include" -I"$spec/include/suitesparse")
        sources=("$src/$project"/Source/*.c)
        ;;
    libgit2)
        cc+=(-std=gnu90 -D_GNU_SOURCE -D_WASI_EMULATED_MMAN -D_WASI_EMULATED_GETPID
             -I"$spec/include" -I"$spec/include/uv/wasi-posix"
             -I"$src/src/libgit2" -I"$src/src/util" -I"$src/include"
             -I"$src/deps/llhttp" -I"$src/deps/xdiff" -DOPENSSL_API_COMPAT=0x10100000L
             '-DSHA1DC_CUSTOM_INCLUDE_SHA1_C="git2_util.h"'
             '-DSHA1DC_CUSTOM_INCLUDE_UBC_CHECK_C="git2_util.h"' -DSHA1DC_NO_STANDARD_INCLUDES=1)
        sources=("$src"/src/util/{*,allocators/*,unix/map,unix/realpath,hash/collisiondetect,hash/sha1dc/*,hash/openssl}.c
                 "$src"/src/libgit2/{*,streams/*,transports/*}.c "$src"/deps/{llhttp,xdiff}/*.c)
        ;;
    *) echo "unknown library $name" >&2; exit 2 ;;
esac
extra=()
case $name in
    libgmp)
        archive="$work/.libs/libgmp.a"
        "${cc[@]}" -c "$spec/wasm-gmp.c" -o "$work/shim.o"
        extra=("$work/shim.o" $(grep '^--wrap=__gmp_' "$spec/wasi-link-flags.rsp"))
        ;;
    libmpfr) archive="$work/src/.libs/libmpfr.a" ;;
    *)
        for i in "${!sources[@]}"; do
            "${cc[@]}" -c "${sources[i]}" -o "$work/$i.o"
        done
        archive="$work/$name.a"
        llvm-ar rcs "$archive" "$work"/*.o
        ;;
esac
bash "$spec/link-library.sh" wasm-ld "$arch" "$archive" "$name.wasm" "${extra[@]}"
