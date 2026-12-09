; One block leaves both loops of a nest by backward edges, two of them to the
; same header: both loops poll, the inner one in a register.
target triple = "wasm32-unknown-wasip1"

; CHECK-LABEL: define i64 @two_edges(
; CHECK-COUNT-2: call void @jl_wasm_loop_poll()
; CHECK-NOT: call void @jl_wasm_loop_poll()
; CHECK: ret i64
define i64 @two_edges(i64 %n) {
entry:
  br label %outer

outer:
  %j = phi i64 [ 0, %entry ], [ %j1, %latch ]
  br label %inner

inner:
  %i = phi i64 [ %j, %outer ], [ %i1, %latch ], [ %i1, %latch ]
  %i1 = add i64 %i, 1
  %j1 = add i64 %j, 1
  br label %latch

latch:
  %r = urem i64 %i1, 3
  %done = icmp uge i64 %i1, %n
  %k = select i1 %done, i64 7, i64 %r
  switch i64 %k, label %exit [
    i64 0, label %inner
    i64 1, label %inner
    i64 2, label %outer
  ]

exit:
  ret i64 %i1
}
