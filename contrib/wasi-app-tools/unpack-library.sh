#!/bin/bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
set -eu
spec=$(cd "$(dirname "$0")" && pwd)
case $1 in
    libgmp) source=gmp ;;
    libmpfr) source=mpfr ;;
    libbtf|libklu|libldl) source=SuiteSparse ;;
    libgit2) source=libgit2 ;;
    *) echo "unknown library $1" >&2; exit 2 ;;
esac
read -r archive < "$spec/sources/$source.archive"
mkdir "$2"
tar -xf "$spec/sources/$archive" --strip-components=1 -C "$2"
cd "$2"
case $source in
    gmp)
        for p in exception alloc_overflow mpz_realloc wasi-powm wasi-iset-d; do
            patch -p1 < "$spec/patches/gmp-$p.patch"
        done ;;
    libgit2) patch -p1 < "$spec/patches/libgit2-wasi.patch" ;;
    SuiteSparse) patch -p1 < "$spec/patches/libsuitesparse-wasi-blas-lengths.patch" ;;
esac
