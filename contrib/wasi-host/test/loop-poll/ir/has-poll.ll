; A loop that already polls is left as it is; another loop in the same
; function gets its poll.
target triple = "wasm32-unknown-wasip1"

@jl_wasm_loop_budget = external global i32
declare void @jl_wasm_loop_poll()

; CHECK-LABEL: define i64 @two_loops(
; CHECK-COUNT-2: call void @jl_wasm_loop_poll()
; CHECK-NOT: call void @jl_wasm_loop_poll()
; CHECK: ret i64
define i64 @two_loops(i64 %n) {
entry:
  br label %l1

l1:
  %i = phi i64 [ 0, %entry ], [ %i1, %l1 ]
  %i1 = add i64 %i, 1
  call void @jl_wasm_loop_poll()
  %c1 = icmp ult i64 %i1, %n
  br i1 %c1, label %l1, label %mid

mid:
  br label %l2

l2:
  %j = phi i64 [ %i1, %mid ], [ %j1, %l2 ]
  %j1 = mul i64 %j, 3
  %c2 = icmp ult i64 %j1, %n
  br i1 %c2, label %l2, label %exit

exit:
  ret i64 %j1
}
