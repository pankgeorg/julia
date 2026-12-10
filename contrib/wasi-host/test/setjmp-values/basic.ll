; A value defined before a setjmp and used after it gets one slot, stored at its
; definition and loaded at the uses a return of setjmp reaches; an address in the
; frame is recomputed there; a value defined and used after the setjmp is unchanged.
target datalayout = "e-m:e-p:64:64-i64:64-i128:128-n32:64-S128"
target triple = "wasm64-unknown-wasip1"

declare i32 @setjmp(ptr) returns_twice
declare ptr @f(ptr)
declare void @use(ptr)

; CHECK-LABEL: define void @basic(
; CHECK: top:
; CHECK: %v.setjmp = alloca ptr
; CHECK-NOT: alloca ptr
; CHECK: %frame = alloca [4 x ptr]
; CHECK: %v = call ptr @f(ptr %arg)
; CHECK-NEXT: store ptr %v, ptr %v.setjmp
; CHECK: call i32 @setjmp
; CHECK: try:
; CHECK-NEXT: %v.reload{{[0-9]*}} = load ptr, ptr %v.setjmp
; CHECK-NEXT: %w = call ptr @f(ptr %v.reload{{[0-9]*}})
; CHECK-NEXT: call void @use(ptr %w)
; CHECK: catch:
; CHECK-NEXT: %v.reload{{[0-9]*}} = load ptr, ptr %v.setjmp
; CHECK-NEXT: call void @use(ptr %v.reload
; CHECK-NEXT: %slot{{[0-9]+}} = getelementptr inbounds ptr, ptr %frame, i64 2
; CHECK-NEXT: call void @use(ptr %slot{{[0-9]+}})
; CHECK: done:
; CHECK-NOT: store
define void @basic(ptr %arg) {
top:
  %frame = alloca [4 x ptr], align 16
  %eh = alloca [40 x i64], align 16
  %slot = getelementptr inbounds ptr, ptr %frame, i64 2
  %v = call ptr @f(ptr %arg)
  store ptr %v, ptr %slot
  %sj = call i32 @setjmp(ptr %eh) returns_twice
  %z = icmp eq i32 %sj, 0
  br i1 %z, label %try, label %catch
try:
  %w = call ptr @f(ptr %v)
  call void @use(ptr %w)
  br label %done
catch:
  call void @use(ptr %v)
  call void @use(ptr %slot)
  br label %done
done:
  ret void
}

; A function without setjmp is unchanged.
; CHECK-LABEL: define void @plain(
; CHECK-NEXT: top:
; CHECK-NEXT: %v = call ptr @f(ptr %arg)
; CHECK-NEXT: call void @use(ptr %v)
; CHECK-NEXT: ret void
define void @plain(ptr %arg) {
top:
  %v = call ptr @f(ptr %arg)
  call void @use(ptr %v)
  ret void
}
