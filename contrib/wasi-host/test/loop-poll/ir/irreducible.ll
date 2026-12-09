; A cycle with two entries, which no natural loop describes, polls on its
; backward edge.
target triple = "wasm32-unknown-wasip1"

; CHECK-LABEL: define i64 @irreducible(
; CHECK: call void @jl_wasm_loop_poll()
define i64 @irreducible(i1 %c, i64 %n) {
entry:
  br i1 %c, label %a, label %b

a:
  %x = phi i64 [ 0, %entry ], [ %y1, %b ]
  %x1 = add i64 %x, 1
  %d = icmp ult i64 %x1, %n
  br i1 %d, label %b, label %exit

b:
  %y = phi i64 [ 0, %entry ], [ %x1, %a ]
  %y1 = add i64 %y, 2
  %e = icmp ult i64 %y1, %n
  br i1 %e, label %a, label %exit

exit:
  %z = phi i64 [ %x1, %a ], [ %y1, %b ]
  ret i64 %z
}
