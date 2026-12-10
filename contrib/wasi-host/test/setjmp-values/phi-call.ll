; A PHI operand that the lowering would take from outside the PHI's incoming
; block, once it splits blocks at calls (here a call's own result, and a value
; followed by a call in its block), is copied at the end of the incoming block.
; One defined in that block after its last call is left as it is.
target datalayout = "e-m:e-p:64:64-i64:64-i128:128-n32:64-S128"
target triple = "wasm64-unknown-wasip1"

declare i32 @setjmp(ptr) returns_twice
declare ptr @f(ptr)

; CHECK-LABEL: define ptr @phi_call(
; CHECK: a:
; CHECK-NEXT: %x = call ptr @f(ptr %p)
; CHECK-NEXT: %x.fr = freeze ptr %x
; CHECK-NEXT: br label %join
; CHECK: b:
; CHECK-NEXT: %y = getelementptr i8, ptr %p, i64 8
; CHECK-NEXT: %u = call ptr @f(ptr %y)
; CHECK-NEXT: %y.fr = freeze ptr %y
; CHECK-NEXT: br label %join
; CHECK: c:
; CHECK-NEXT: %w = call ptr @f(ptr %p)
; CHECK-NEXT: %z = getelementptr i8, ptr %w, i64 16
; CHECK-NEXT: br label %join
; CHECK: join:
; CHECK-NEXT: %r = phi ptr [ %x.fr, %a ], [ %y.fr, %b ], [ %z, %c ]
define ptr @phi_call(ptr %p, i32 %k) {
top:
  %eh = alloca [40 x i64], align 16
  %sj = call i32 @setjmp(ptr %eh) returns_twice
  %t = icmp eq i32 %sj, 0
  br i1 %t, label %try, label %catch
try:
  switch i32 %k, label %c [ i32 0, label %a
                            i32 1, label %b ]
a:
  %x = call ptr @f(ptr %p)
  br label %join
b:
  %y = getelementptr i8, ptr %p, i64 8
  %u = call ptr @f(ptr %y)
  br label %join
c:
  %w = call ptr @f(ptr %p)
  %z = getelementptr i8, ptr %w, i64 16
  br label %join
join:
  %r = phi ptr [ %x, %a ], [ %y, %b ], [ %z, %c ]
  ret ptr %r
catch:
  ret ptr null
}
