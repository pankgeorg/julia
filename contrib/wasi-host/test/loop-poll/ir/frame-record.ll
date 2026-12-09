; A function whose frame record the optimizer removed gets it back once it
; polls: linked after the stack check, unlinked at each return.
target datalayout = "e-m:e-p:32:32-p10:8:8-p20:8:8-i64:64-i128:128-n32:64-S128-ni:1:10:20"
target triple = "wasm32-unknown-wasip1"

@ci = internal global ptr null

declare void @jl_wasm_stack_check()

; CHECK-LABEL: define i64 @recordless(
; CHECK: %wasm_frame = alloca [4 x i32], align 4, !julia.wasm_frame
; CHECK: call void @jl_wasm_stack_check()
; CHECK: store i32 3, ptr
; CHECK: store i32 6, ptr
; CHECK: %wasm_frame_prev = load ptr, ptr %gcstack
; CHECK: load ptr, ptr @ci
; CHECK: store ptr {{%.*}}, ptr %gcstack
; CHECK: call void @jl_wasm_loop_poll()
; CHECK: store ptr %wasm_frame_prev, ptr %gcstack
; CHECK-NEXT: ret i64
define i64 @recordless(ptr swiftself "gcstack" %gcstack, i64 %n) !julia.wasm_frame_record !0 {
entry:
  call void @jl_wasm_stack_check()
  br label %l

l:
  %i = phi i64 [ 0, %entry ], [ %i1, %l ]
  %h = phi i64 [ 1, %entry ], [ %h1, %l ]
  %m = mul i64 %h, 1540483477
  %h1 = xor i64 %m, %i
  %i1 = add i64 %i, 1
  %c = icmp slt i64 %i1, %n
  br i1 %c, label %l, label %exit

exit:
  ret i64 %h1
}

; A function that keeps its record is left with the one it has.
; CHECK-LABEL: define i64 @recorded(
; CHECK: alloca [4 x i32], align 4, !julia.wasm_frame
; CHECK-NOT: alloca
; CHECK: ret i64
define i64 @recorded(ptr swiftself "gcstack" %gcstack, i64 %n) !julia.wasm_frame_record !0 {
entry:
  %rec = alloca [4 x i32], align 4, !julia.wasm_frame !1
  call void @jl_wasm_stack_check()
  br label %l

l:
  %i = phi i64 [ 0, %entry ], [ %i1, %l ]
  store volatile i64 %i, ptr %rec
  %i1 = add i64 %i, 1
  %c = icmp slt i64 %i1, %n
  br i1 %c, label %l, label %exit

exit:
  ret i64 %i1
}

!0 = !{ptr @ci, !"load", i32 6}
!1 = !{}
