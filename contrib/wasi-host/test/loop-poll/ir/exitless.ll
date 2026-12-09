; A loop without exits keeps its budget in a register and polls; there is no
; exit to store the budget at.
target triple = "wasm32-unknown-wasip1"

; CHECK-LABEL: define void @exitless(
; CHECK: load i32, ptr @jl_wasm_loop_budget
; CHECK: call void @jl_wasm_loop_poll()
; CHECK-NOT: store i32 {{.*}}, ptr @jl_wasm_loop_budget
define void @exitless(ptr %p) {
entry:
  br label %l

l:
  %i = phi i64 [ 0, %entry ], [ %i1, %l ]
  %i1 = add i64 %i, 1
  store volatile i64 %i1, ptr %p
  br label %l
}
