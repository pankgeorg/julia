; A loop closed by an invoke polls after the invoke returns normally, so that
; nothing that may throw lies outside the invoke's unwind edge.
target triple = "wasm32-unknown-wasip1"

declare void @f()
declare i32 @personality(...)

; CHECK-LABEL: define void @closed_by_invoke(
; CHECK-NOT: jl_wasm_loop_poll
; CHECK: invoke void @f()
; CHECK-NEXT: to label %[[EDGE:.*]] unwind label %lp
; CHECK: [[EDGE]]:
; CHECK: invoke void @jl_wasm_loop_poll()
; CHECK-NEXT: to label %{{.*}} unwind label %lp
; CHECK: lp:
; CHECK-NEXT: landingpad
define void @closed_by_invoke(i64 %n) personality ptr @personality {
entry:
  br label %h

h:
  %i = phi i64 [ 0, %entry ], [ %i1, %h ]
  %i1 = add i64 %i, 1
  invoke void @f()
          to label %h unwind label %lp

lp:
  %l = landingpad { ptr, i32 }
          cleanup
  ret void
}
