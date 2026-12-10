; A PHI defined before the setjmp is stored after the PHIs of its block; a PHI user
; after the setjmp loads at the end of its incoming block, once per block, and takes
; a copy of the load there.
target datalayout = "e-m:e-p:64:64-i64:64-i128:128-n32:64-S128"
target triple = "wasm64-unknown-wasip1"

declare i32 @setjmp(ptr) returns_twice
declare i64 @g(i64)

; CHECK-LABEL: define i64 @phi(
; CHECK: %p.setjmp = alloca i64
; CHECK: head:
; CHECK-NEXT: %p = phi i64
; CHECK-NEXT: store i64 %p, ptr %p.setjmp
; CHECK: catch:
; CHECK-NEXT: %x = call i64 @g(i64 0)
; CHECK-NEXT: %p.reload = load i64, ptr %p.setjmp
; CHECK-NEXT: %p.fr = freeze i64 %p.reload
; CHECK-NEXT: switch i64 %x, label %done [
; CHECK: done:
; CHECK-NEXT: %r = phi i64 [ %y.fr, %try ], [ %p.fr, %catch ], [ %p.fr, %catch ]
define i64 @phi(i64 %a, i1 %c) {
top:
  %eh = alloca [40 x i64], align 16
  br i1 %c, label %l, label %r0
l:
  br label %head
r0:
  br label %head
head:
  %p = phi i64 [ 1, %l ], [ %a, %r0 ]
  %sj = call i32 @setjmp(ptr %eh) returns_twice
  %z = icmp eq i32 %sj, 0
  br i1 %z, label %try, label %catch
try:
  %y = call i64 @g(i64 %p)
  br label %done
catch:
  %x = call i64 @g(i64 0)
  switch i64 %x, label %done [ i64 1, label %done ]
done:
  %r = phi i64 [ %y, %try ], [ %p, %catch ], [ %p, %catch ]
  ret i64 %r
}
