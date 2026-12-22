; This file is a part of Julia. License is MIT: https://julialang.org/license

; The full pipeline needs no runtime offsets for plain integer arithmetic.
; RUN: opt --load-pass-plugin=libjulia-codegen%{shlibext} -passes='julia<level=0>' -S %s | FileCheck %s
; RUN: opt --load-pass-plugin=libjulia-codegen%{shlibext} -passes='julia<level=1>' -S %s | FileCheck %s
; RUN: opt --load-pass-plugin=libjulia-codegen%{shlibext} -passes='julia<level=2>' -S %s | FileCheck %s
; RUN: opt --load-pass-plugin=libjulia-codegen%{shlibext} -passes='julia<level=3>' -S %s | FileCheck %s
; RUN: opt --load-pass-plugin=libjulia-codegen%{shlibext} -mtriple=i686-unknown-linux-gnu -passes='julia<level=0>' -S %s | FileCheck %s
; RUN: opt --load-pass-plugin=libjulia-codegen%{shlibext} -mtriple=i686-unknown-linux-gnu -passes='julia<level=1>' -S %s | FileCheck %s
; RUN: opt --load-pass-plugin=libjulia-codegen%{shlibext} -mtriple=i686-unknown-linux-gnu -passes='julia<level=2>' -S %s | FileCheck %s
; RUN: opt --load-pass-plugin=libjulia-codegen%{shlibext} -mtriple=i686-unknown-linux-gnu -passes='julia<level=3>' -S %s | FileCheck %s

target datalayout = "e-p:32:32"
target triple = "aarch64-unknown-linux-gnu_ilp32"

; CHECK: target datalayout = "e-p:32:32"
; CHECK-LABEL: @add(i32 %x)
; CHECK: %r = add i32 %x, 7
; CHECK-NEXT: ret i32 %r
define i32 @add(i32 %x) {
  %r = add i32 %x, 7
  ret i32 %r
}

; CHECK: declare noalias nonnull ptr @{{i?}}jl_gc_small_alloc(ptr, i32, i32, i32)
