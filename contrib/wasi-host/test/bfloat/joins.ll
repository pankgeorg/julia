; This file is a part of Julia. License is MIT: https://julialang.org/license

; CHECK-LABEL: define i16 @loaded(
; CHECK: %x = load bfloat
; CHECK-NEXT: [[BITS:%.*]] = bitcast bfloat %x to i16
; CHECK: %value = phi i16 [ [[BITS]], %left ], [ 0, %right ]
; CHECK-NEXT: ret i16 %value
; ASM-LABEL: loaded:
; ASM: i32.load16_u
define i16 @loaded(ptr %p, i1 %cond) {
entry:
  %x = load bfloat, ptr %p
  br i1 %cond, label %left, label %right
left:
  br label %join
right:
  br label %join
join:
  %value = phi bfloat [ %x, %left ], [ 0.0, %right ]
  %bits = bitcast bfloat %value to i16
  ret i16 %bits
}

; CHECK-LABEL: define swiftcc i16 @choose(i16 %a, i16 %b, i1 %cond)
; CHECK: %value = phi i16 [ %a, %left ], [ %b, %right ]
; CHECK-NEXT: ret i16 %value
; ASM-LABEL: choose:
define swiftcc bfloat @choose(bfloat %a, bfloat %b, i1 %cond) {
entry:
  br i1 %cond, label %left, label %right
left:
  br label %join
right:
  br label %join
join:
  %value = phi bfloat [ %a, %left ], [ %b, %right ]
  ret bfloat %value
}

; CHECK-LABEL: define swiftcc i16 @loop(
; CHECK: %start = call swiftcc i16 @choose(
; CHECK: %current = phi i16 [ %start, %entry ], [ %next, %body ]
; CHECK: %next = select i1 %cond, i16 %current, i16 %b
; CHECK: store i16 %next
; CHECK: ret i16 %next
; ASM-LABEL: loop:
; ASM: i32.select
define swiftcc bfloat @loop(bfloat %a, bfloat %b, i1 %cond, i32 %count, ptr %out) {
entry:
  %start = call swiftcc bfloat @choose(bfloat %a, bfloat %b, i1 %cond)
  br label %body
body:
  %current = phi bfloat [ %start, %entry ], [ %next, %body ]
  %i = phi i32 [ %count, %entry ], [ %dec, %body ]
  %next = select nnan i1 %cond, bfloat %current, bfloat %b
  %dec = sub i32 %i, 1
  %done = icmp eq i32 %dec, 0
  br i1 %done, label %exit, label %body
exit:
  store bfloat %next, ptr %out
  ret bfloat %next
}
