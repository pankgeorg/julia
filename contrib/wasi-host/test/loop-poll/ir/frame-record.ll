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


; A record the main pipeline left linked without its fields gets them stored
; again right before the link: pc 1, the frame's header, the previous head of
; the chain and the CodeInstance.
declare noalias ptr @jl_gc_small_alloc(ptr, i32, i32, ptr) memory(argmem: read, inaccessiblemem: readwrite)
declare ptr @jl_get_pgcstack()
@jl_pgcstack_func_slot = external global ptr

; CHECK-LABEL: define ptr @fieldless(
; CHECK: [[S0:%.*]] = getelementptr inbounds i32, ptr %rec, i32 0
; CHECK-NEXT: store i32 3, ptr [[S0]]
; CHECK-NEXT: [[S1:%.*]] = getelementptr inbounds i32, ptr %rec, i32 1
; CHECK-NEXT: store i32 6, ptr [[S1]]
; CHECK-NEXT: [[PREV:%.*]] = load ptr, ptr %gcstack
; CHECK-NEXT: [[S2:%.*]] = getelementptr inbounds i32, ptr %rec, i32 2
; CHECK-NEXT: store ptr [[PREV]], ptr [[S2]]
; CHECK-NEXT: [[CODE:%.*]] = load ptr, ptr @ci
; CHECK-NEXT: [[S3:%.*]] = getelementptr inbounds i32, ptr %rec, i32 3
; CHECK-NEXT: store ptr [[CODE]], ptr [[S3]]
; CHECK-NEXT: store ptr %head, ptr %gcstack
; CHECK-NEXT: call ptr @jl_gc_small_alloc
define ptr @fieldless(ptr swiftself "gcstack" %gcstack) !julia.wasm_frame_record !0 {
entry:
  %rec = alloca [4 x i32], align 4, !julia.wasm_frame !1
  call void @jl_wasm_stack_check()
  %prev = load ptr, ptr %gcstack, align 4
  %head = getelementptr inbounds i32, ptr %rec, i32 1
  store ptr %head, ptr %gcstack, align 4
  %o = call ptr @jl_gc_small_alloc(ptr %gcstack, i32 0, i32 16, ptr null)
  store ptr %prev, ptr %gcstack, align 4
  ret ptr %o
}

; The same where the chain is reached through the getter, called directly or
; through the slot an image fills at load time.
; CHECK-LABEL: define ptr @fieldless_getter(
; CHECK: [[S0:%.*]] = getelementptr inbounds i32, ptr %rec, i32 0
; CHECK-NEXT: store i32 3, ptr [[S0]]
; CHECK-NEXT: [[S1:%.*]] = getelementptr inbounds i32, ptr %rec, i32 1
; CHECK-NEXT: store i32 6, ptr [[S1]]
; CHECK-NEXT: [[PREV:%.*]] = load ptr, ptr %pgcstack
; CHECK-NEXT: [[S2:%.*]] = getelementptr inbounds i32, ptr %rec, i32 2
; CHECK-NEXT: store ptr [[PREV]], ptr [[S2]]
; CHECK-NEXT: [[CODE:%.*]] = load ptr, ptr @ci
; CHECK-NEXT: [[S3:%.*]] = getelementptr inbounds i32, ptr %rec, i32 3
; CHECK-NEXT: store ptr [[CODE]], ptr [[S3]]
; CHECK-NEXT: store ptr %head, ptr %pgcstack
; CHECK-NEXT: call ptr @jl_gc_small_alloc
define ptr @fieldless_getter(ptr %f, ptr %args, i32 %nargs) !julia.wasm_frame_record !0 {
entry:
  %rec = alloca [4 x i32], align 4, !julia.wasm_frame !1
  %pgcstack = call ptr @jl_get_pgcstack()
  call void @jl_wasm_stack_check()
  %prev = load ptr, ptr %pgcstack, align 4
  %head = getelementptr inbounds i32, ptr %rec, i32 1
  store ptr %head, ptr %pgcstack, align 4
  %o = call ptr @jl_gc_small_alloc(ptr %pgcstack, i32 0, i32 16, ptr null)
  store ptr %prev, ptr %pgcstack, align 4
  ret ptr %o
}

; CHECK-LABEL: define ptr @fieldless_image(
; CHECK: [[S0:%.*]] = getelementptr inbounds i32, ptr %rec, i32 0
; CHECK-NEXT: store i32 3, ptr [[S0]]
; CHECK-NEXT: [[S1:%.*]] = getelementptr inbounds i32, ptr %rec, i32 1
; CHECK-NEXT: store i32 6, ptr [[S1]]
; CHECK-NEXT: [[PREV:%.*]] = load ptr, ptr %pgcstack
; CHECK-NEXT: [[S2:%.*]] = getelementptr inbounds i32, ptr %rec, i32 2
; CHECK-NEXT: store ptr [[PREV]], ptr [[S2]]
; CHECK-NEXT: [[CODE:%.*]] = load ptr, ptr @ci
; CHECK-NEXT: [[S3:%.*]] = getelementptr inbounds i32, ptr %rec, i32 3
; CHECK-NEXT: store ptr [[CODE]], ptr [[S3]]
; CHECK-NEXT: store ptr %head, ptr %pgcstack
; CHECK-NEXT: call ptr @jl_gc_small_alloc
define ptr @fieldless_image(ptr %f, ptr %args, i32 %nargs) !julia.wasm_frame_record !0 {
entry:
  %rec = alloca [4 x i32], align 4, !julia.wasm_frame !1
  %getter = load ptr, ptr @jl_pgcstack_func_slot, align 4
  %pgcstack = call ptr %getter()
  call void @jl_wasm_stack_check()
  %prev = load ptr, ptr %pgcstack, align 4
  %head = getelementptr inbounds i32, ptr %rec, i32 1
  store ptr %head, ptr %pgcstack, align 4
  %o = call ptr @jl_gc_small_alloc(ptr %pgcstack, i32 0, i32 16, ptr null)
  store ptr %prev, ptr %pgcstack, align 4
  ret ptr %o
}

; A record whose fields precede its link is left as it is.
; CHECK-LABEL: define ptr @complete(
; CHECK: store i32 3, ptr %rec
; CHECK-NOT: store i32 3
; CHECK: store ptr %head, ptr %gcstack
; CHECK-NOT: store
; CHECK: call ptr @jl_gc_small_alloc
; CHECK-NEXT: store ptr %prev, ptr %gcstack
; CHECK-NEXT: ret ptr %o
define ptr @complete(ptr swiftself "gcstack" %gcstack) !julia.wasm_frame_record !0 {
entry:
  %rec = alloca [4 x i32], align 4, !julia.wasm_frame !1
  call void @jl_wasm_stack_check()
  store i32 3, ptr %rec, align 4
  %head = getelementptr inbounds i32, ptr %rec, i32 1
  store i32 6, ptr %head, align 4
  %prev = load ptr, ptr %gcstack, align 4
  %s2 = getelementptr inbounds i32, ptr %rec, i32 2
  store ptr %prev, ptr %s2, align 4
  %code = load ptr, ptr @ci, align 4
  %s3 = getelementptr inbounds i32, ptr %rec, i32 3
  store ptr %code, ptr %s3, align 4
  store ptr %head, ptr %gcstack, align 4
  %o = call ptr @jl_gc_small_alloc(ptr %gcstack, i32 0, i32 16, ptr null)
  store ptr %prev, ptr %gcstack, align 4
  ret ptr %o
}

!0 = !{ptr @ci, !"load", i32 6}
!1 = !{}
