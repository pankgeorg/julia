; This file is a part of Julia. License is MIT: https://julialang.org/license

; RUN: opt --load-pass-plugin=libjulia-codegen%{shlibext} -passes='function(AllocOpt)' -S %s | FileCheck %s
; RUN: opt --load-pass-plugin=libjulia-codegen%{shlibext} -passes='function(AllocOpt)' -mtriple=i686-unknown-linux-gnu -S %s | FileCheck %s

target datalayout = "e-p:32:32"
target triple = "aarch64-unknown-linux-gnu_ilp32"

; CHECK-LABEL: define i32 @identity(i32 %x)
; CHECK-NEXT: ret i32 %x
; CHECK-NEXT: }
define i32 @identity(i32 %x) {
  ret i32 %x
}
