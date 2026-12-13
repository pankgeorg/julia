; This file is a part of Julia. License is MIT: https://julialang.org/license

declare swiftcc bfloat @callee(bfloat)

; CHECK: declare swiftcc i16 @callee(i16)
; CHECK-LABEL: define swiftcc i16 @caller(i16
; CHECK: %result = musttail call swiftcc i16 @callee(i16
; CHECK-NEXT: ret i16 %result
; ASM-LABEL: caller:
; ASM: return_call callee
define swiftcc bfloat @caller(bfloat %a) {
  %result = musttail call swiftcc bfloat @callee(bfloat %a)
  ret bfloat %result
}
