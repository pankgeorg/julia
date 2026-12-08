; This file is a part of Julia. License is MIT: https://julialang.org/license

; REQUIRES: webassembly, runtime-layout-tools

; RUN: opt --load-pass-plugin=libjulia-codegen%{shlibext} -passes='JuliaMultiVersioning,CPUFeatures,CheckJuliaRuntimeLayout,function(AllocOpt),RemoveNI,function(LateLowerGCFrame,FinalLowerGC),LowerPTLSPass<imaging>,RemoveJuliaAddrspaces,function(DemoteFloat16)' -S %s -o %t.ll
; RUN: FileCheck %s < %t.ll
; RUN: llc -filetype=obj -wasm-enable-sjlj -wasm-use-legacy-eh=false %t.ll -o %t.o
; RUN: llvm-readobj --file-headers %t.o | FileCheck %s --check-prefix=OBJECT
; RUN: opt --load-pass-plugin=libjulia-codegen%{shlibext} -passes='julia<level=2;dump_native>' -debug-pass-manager %s -o %t.opt.bc 2>&1 | FileCheck %s --check-prefix=ORDER
; RUN: llc -filetype=obj -wasm-enable-sjlj -wasm-use-legacy-eh=false %t.opt.bc -o %t.opt.o
; RUN: llvm-readobj --file-headers %t.opt.o | FileCheck %s --check-prefix=OBJECT
; RUN: llvm-objdump -d %t.opt.o | FileCheck %s --check-prefix=SIMD
; RUN: llvm-dis %t.opt.bc -o - | FileCheck %s --check-prefix=TARGET
; RUN: sed 's/!"wasm64-unknown-wasip1", i32 8/!"wasm64-unknown-wasip1", i32 4/' %s | not --crash opt --load-pass-plugin=libjulia-codegen%{shlibext} -passes='function(AllocOpt)' -disable-output 2>&1 | FileCheck %s --check-prefix=MISMATCH

; RUN: sed 's/!95 = !{!96}/!95 = !{!96, !96}/' %s | not --crash opt --load-pass-plugin=libjulia-codegen%{shlibext} -passes='JuliaMultiVersioning' -disable-output 2>&1 | FileCheck %s --check-prefix=BADTARGET
; RUN: sed 's/, !93, !94/, !94/; s/, !90}/}/' %s | opt --load-pass-plugin=libjulia-codegen%{shlibext} -passes='JuliaMultiVersioning,CPUFeatures' -S | FileCheck %s --check-prefix=TARGET
; RUN: sed 's/!{!0, !92/!{!92/' %s | not --crash opt --load-pass-plugin=libjulia-codegen%{shlibext} -passes='function(AllocOpt)' -disable-output 2>&1 | FileCheck %s --check-prefix=MISSING

; RUN: opt --load-pass-plugin=libjulia-codegen%{shlibext} -passes='LowerPTLSPass<no-imaging>' -S %s | FileCheck %s --check-prefix=NOIMAGE

; The layout constants were measured with contrib/runtime-layout.c compiled for wasm64-unknown-wasip1.
target triple = "wasm64-unknown-wasip1"
target datalayout = "e-m:e-p:64:64-p20:8:8-i64:64-i128:128-n32:64-S128-ni:1:10:11:12:13:20"

; CHECK: target datalayout = "{{.*}}-ni:1:20"
; CHECK: @jl_pgcstack_func_slot = external hidden global ptr
; CHECK: @jl_image_tls_offset = external hidden global i64
; BADTARGET: LLVM ERROR: Julia WebAssembly images require one CPU target
; MISSING: LLVM ERROR: Julia runtime layout record is required for a cross-target module
; SIMD: i32x4.add
; MISMATCH: LLVM ERROR: Julia runtime layout disagrees with module target or pointer size
; OBJECT: Format: WASM
; OBJECT: Arch: wasm64
; OBJECT: AddressSize: 64bit
; ORDER: Running pass: {{.*}}FinalLowerGCPass
; ORDER: Running pass: {{.*}}RemoveJuliaAddrspacesPass
; ORDER: Running pass: {{.*}}LoopVectorizePass

@tag = external global i8, align 16

; TARGET: @jl_fvar_count_0 = hidden {{(local_unnamed_addr )?}}constant i64 2
; TARGET: @jl_fvar_ptrs_0 = hidden {{(local_unnamed_addr )?}}global [2 x ptr] [ptr @uses_simd, ptr @simd_add]
@jl_fvars = global [2 x ptr] [ptr @uses_simd, ptr @simd_add]
@jl_fvar_idxs = hidden constant [2 x i32] [i32 0, i32 1]

declare ptr @julia.get_pgcstack()
declare ptr @julia.get_pgcstack_or_new()
declare ptr addrspace(10) @julia.gc_alloc_obj(ptr, i64, ptr addrspace(10))
declare ptr addrspace(10) @julia.gc_alloc_memory(ptr, i64, ptr addrspace(10), i64, i1)
declare ptr addrspace(13) @julia.gc_loaded(ptr addrspace(10), ptr)
declare void @julia.object_write_barrier(ptr addrspace(10), ...)
declare void @observe(ptr addrspace(10))
declare ptr addrspace(10) @produce()
declare { ptr addrspace(10), i32 } @produce_aggregate()
declare void @foreign()
declare ptr addrspace(20) @observe_ref(ptr addrspace(20))

; NOIMAGE-LABEL: define void @allocations(
; NOIMAGE: call ptr @{{i?}}jl_get_pgcstack()
; CHECK-LABEL: define void @allocations(
; CHECK: [[FRAME:%.*]] = alloca ptr, i32 4, align 16
; CHECK: call void @llvm.memset.p0.i64(ptr align 16 [[FRAME]], i8 0, i64 32, i1 false)
; CHECK: [[GETTER:%.*]] = load ptr, ptr @jl_pgcstack_func_slot, align 8
; CHECK: [[PGCSTACK:%.*]] = call ptr [[GETTER]]()
; CHECK: store i64 8, ptr %frame.nroots, align 8
; CHECK: [[PREV:%.*]] = getelementptr inbounds ptr, ptr [[FRAME]], i32 1
; CHECK: store ptr [[FRAME]], ptr [[PGCSTACK]], align 8
; CHECK: getelementptr inbounds i8, ptr [[PGCSTACK]], i32 -160
; CHECK: getelementptr inbounds i8, ptr %task, i32 176
; CHECK: load ptr, ptr %ptls_field, align 8
; CHECK: call {{.*}} @{{i?}}jl_gc_small_alloc(ptr %ptls_load, i32 600, i32 32, i64 ptrtoint (ptr @tag to i64))
; CHECK: call {{.*}} @{{i?}}jl_gc_big_alloc(ptr %ptls_load{{[0-9]+}}, i64 4104, i64 ptrtoint (ptr @tag to i64))
; CHECK: getelementptr inbounds i64, ptr %parent, i64 -1
; CHECK: load atomic volatile i64, ptr %parent.tag_addr unordered, align 8
; CHECK: and i64 %parent.tag, 3
; CHECK: and i64 %parent.tag, 4
; CHECK: and i64 {{%.*}}, 9
; CHECK: call void @{{i?}}jl_gc_queue_root(ptr %parent)
; CHECK: load ptr, ptr {{%.*}}, align 8
; CHECK: store ptr %frame.prev{{[0-9]*}}, ptr [[PGCSTACK]], align 8
define void @allocations(ptr addrspace(10) %parent, ptr addrspace(10) %child) {
entry:
  %pgcstack = call ptr @julia.get_pgcstack()
  %task = getelementptr inbounds i8, ptr %pgcstack, i32 -160
  %small = call ptr addrspace(10) @julia.gc_alloc_obj(ptr %task, i64 12, ptr addrspace(10) addrspacecast (ptr @tag to ptr addrspace(10)))
  %big = call ptr addrspace(10) @julia.gc_alloc_obj(ptr %task, i64 4096, ptr addrspace(10) addrspacecast (ptr @tag to ptr addrspace(10)))
  call void (ptr addrspace(10), ...) @julia.object_write_barrier(ptr addrspace(10) %parent, ptr addrspace(10) %child)
  call void @observe(ptr addrspace(10) %big)
  call void @observe(ptr addrspace(10) %small)
  ret void
}

; CHECK-LABEL: define ptr @heap_memory(ptr swiftself "gcstack" %active)
; CHECK-NOT: @jl_pgcstack_func_slot
; CHECK: call {{.*}} @{{i?}}jl_gc_small_alloc(ptr {{.*}}, i32 1680, i32 2032,
; CHECK: getelementptr inbounds i8, ptr %mem, i64 16
; CHECK: getelementptr inbounds i8, ptr %mem, i64 8
; CHECK: store ptr {{%.*}}, ptr {{%.*}}, align 8
; CHECK: store i64 3, ptr {{%.*}}, align 8
define ptr addrspace(10) @heap_memory(ptr swiftself "gcstack" %pgcstack) {
entry:
  %active = call ptr @julia.get_pgcstack()
  %task = getelementptr inbounds i8, ptr %active, i32 -160
  %mem = call ptr addrspace(10) @julia.gc_alloc_memory(ptr %task, i64 2008, ptr addrspace(10) addrspacecast (ptr @tag to ptr addrspace(10)), i64 3, i1 true)
  ret ptr addrspace(10) %mem
}

; CHECK-LABEL: define ptr @out_of_line_memory(
; CHECK: call {{.*}}dereferenceable(16) ptr @jl_alloc_genericmemory_unchecked(ptr {{.*}}, i64 2009,
; CHECK: getelementptr inbounds i8, ptr %mem, i64 8
; CHECK: load ptr, ptr {{%.*}}, align 8
; CHECK: call void @llvm.memset.p0.i64(ptr align 8
define ptr addrspace(10) @out_of_line_memory(ptr "gcstack" %pgcstack) {
entry:
  %task = getelementptr inbounds i8, ptr %pgcstack, i32 -160
  %mem = call ptr addrspace(10) @julia.gc_alloc_memory(ptr %task, i64 2009, ptr addrspace(10) addrspacecast (ptr @tag to ptr addrspace(10)), i64 4, i1 true)
  ret ptr addrspace(10) %mem
}

; CHECK-LABEL: define double @stack_memory(
; CHECK-NOT: @julia.gc_alloc_memory
; CHECK: store i64 3, ptr {{%.*}}, align 8
; CHECK: getelementptr inbounds i8, ptr %mem, i64 16
; CHECK-NOT: @julia.gc_loaded
; CHECK: store double %x, ptr {{%.*}}, align 8
; CHECK: ret double
define double @stack_memory(ptr %task, double %x) {
entry:
  %mem = call noalias nonnull align 16 ptr addrspace(10) @julia.gc_alloc_memory(ptr %task, i64 24, ptr addrspace(10) addrspacecast (ptr @tag to ptr addrspace(10)), i64 3, i1 false)
  %derived = addrspacecast ptr addrspace(10) %mem to ptr addrspace(11)
  %field = getelementptr inbounds i8, ptr addrspace(11) %derived, i64 8
  %data = load ptr, ptr addrspace(11) %field, align 8
  %loaded = call ptr addrspace(13) @julia.gc_loaded(ptr addrspace(10) %mem, ptr %data)
  %element = getelementptr inbounds i8, ptr addrspace(13) %loaded, i64 8
  store double %x, ptr addrspace(13) %element, align 8
  %result = load double, ptr addrspace(13) %element, align 8
  ret double %result
}

; CHECK-LABEL: define void @adopting_entry(
; CHECK: getelementptr inbounds i8, ptr {{%.*}}, i32 -160
; CHECK: getelementptr inbounds i8, ptr {{%.*}}, i32 176
; CHECK: getelementptr inbounds i8, ptr {{%.*}}, i32 128
; CHECK: store atomic i8 0, ptr {{%.*}} release, align 1
; CHECK: call ptr @{{i?}}jl_autoinit_and_adopt_thread()
; CHECK: call void @jl_wasm_safepoint_poll(ptr {{%.*}})
define void @adopting_entry() {
entry:
  %pgcstack = call ptr @julia.get_pgcstack_or_new()
  call void @foreign()
  store volatile ptr null, ptr %pgcstack
  ret void
}

; CHECK-LABEL: define void @gc_transition(
; CHECK: getelementptr inbounds i8, ptr %ptls, i32 128
; CHECK: store atomic i8 2, ptr {{%.*}} release, align 1
; CHECK: call void @jl_wasm_safepoint_poll(ptr %ptls)
; CHECK: call void @foreign()
; CHECK: call void @jl_wasm_safepoint_poll(ptr %ptls)
define void @gc_transition(ptr "gcstack" %pgcstack, ptr %ptls) {
entry:
  call void @foreign() [ "gc-transition"(ptr %ptls) ]
  ret void
}

; CHECK-LABEL: define void @undefined_root(
; CHECK: %root = phi ptr [ %value, %some ], [ null, %none ]
; CHECK: store ptr %root, ptr {{%.*}}, align 8
; CHECK: call void @foreign()
define void @undefined_root(ptr "gcstack" %pgcstack, i1 %condition) {
entry:
  br i1 %condition, label %some, label %none
some:
  %value = call ptr addrspace(10) @produce()
  br label %join
none:
  br label %join
join:
  %root = phi ptr addrspace(10) [ %value, %some ], [ poison, %none ]
  call void @foreign()
  call void @observe(ptr addrspace(10) %root)
  ret void
}

; CHECK-LABEL: define void @undefined_aggregate(
; CHECK: %value = phi { ptr, i32 } [ %source, %some ], [ { ptr null, i32 7 }, %none ]
; CHECK: call void @foreign()
define void @undefined_aggregate(ptr "gcstack" %pgcstack, i1 %condition) {
entry:
  br i1 %condition, label %some, label %none
some:
  %source = call { ptr addrspace(10), i32 } @produce_aggregate()
  br label %join
none:
  br label %join
join:
  %value = phi { ptr addrspace(10), i32 } [ %source, %some ], [ { ptr addrspace(10) undef, i32 7 }, %none ]
  call void @foreign()
  %root = extractvalue { ptr addrspace(10), i32 } %value, 0
  call void @observe(ptr addrspace(10) %root)
  ret void
}

; CHECK-LABEL: define ptr addrspace(20) @pass_externref(
; CHECK: call ptr addrspace(20) @observe_ref(ptr addrspace(20) %ref)
define ptr addrspace(20) @pass_externref(ptr addrspace(20) %ref) {
  %value = call ptr addrspace(20) @observe_ref(ptr addrspace(20) %ref)
  ret ptr addrspace(20) %value
}

; CHECK-LABEL: define half @half_round(
; CHECK: fadd float
; CHECK: [[ROUND:%.*]] = fptrunc float {{%.*}} to half
; CHECK: fpext half [[ROUND]] to float
; CHECK: fmul float
; CHECK: fptrunc float {{%.*}} to half
define half @half_round(half %x, half %y) {
  %sum = fadd half %x, %y
  %result = fmul half %sum, %y
  ret half %result
}

declare i1 @julia.cpu.supports.simd128()

; TARGET-LABEL: define i1 @uses_simd()
; TARGET-NEXT: ret i1 true
define i1 @uses_simd() {
  %supported = call i1 @julia.cpu.supports.simd128()
  ret i1 %supported
}

define void @simd_add(ptr %out, ptr %a, ptr %b) {
  %lhs = load <4 x i32>, ptr %a
  %rhs = load <4 x i32>, ptr %b
  %sum = add <4 x i32> %lhs, %rhs
  store <4 x i32> %sum, ptr %out
  ret void
}

; TARGET: attributes #{{[0-9]+}} = { {{.*}}"target-cpu"="generic" "target-features"="+exception-handling,+tail-call,+simd128"
; TARGET: !{i32 1, !"julia.mv.specs", ![[SPECS:[0-9]+]]}
; TARGET: ![[SPECS]] = !{![[SPEC:[0-9]+]]}
; TARGET: ![[SPEC]] = !{!"generic", !"+exception-handling,+tail-call,+simd128", i32 0, i32 0}
!llvm.module.flags = !{!0, !92, !93, !94, !97, !98, !90}
!92 = !{i32 1, !"julia.mv.enable", i32 1}
!93 = !{i32 1, !"julia.mv.annotated", i32 1}
!94 = !{i32 1, !"julia.mv.suffix", !"_0"}
!97 = !{i32 1, !"julia.cpu", !"generic"}
!98 = !{i32 1, !"julia.cpu.features", !"+exception-handling,+tail-call,+simd128"}
!90 = !{i32 1, !"julia.mv.specs", !95}
!95 = !{!96}
!96 = !{!"generic", !"+exception-handling,+tail-call,+simd128", i32 0, i32 0}
!0 = !{i32 1, !"julia.runtime.layout", !1}
!1 = !{i32 2, !"wasm64-unknown-wasip1", i32 8, i32 160, i32 176, i32 16, i32 128, i32 1, i32 2, i32 0, i32 0, i32 8, i32 16, i32 16, i32 2024, i32 16, i32 8, i32 3, i32 4, i32 9, i32 16, i32 8, i32 16, i32 16, i32 32, !2}
!2 = !{!3, !4, !5, !6, !7, !8, !9, !10, !11, !12, !13, !14, !15, !16, !17, !18, !19, !20, !21, !22, !23, !24, !25, !26, !27, !28, !29, !30, !31, !32, !33, !34, !35, !36, !37, !38, !39, !40, !41, !42, !43}
!3 = !{i32 0, i32 8, i32 528}
!4 = !{i32 8, i32 16, i32 552}
!5 = !{i32 24, i32 32, i32 600}
!6 = !{i32 40, i32 48, i32 648}
!7 = !{i32 56, i32 64, i32 696}
!8 = !{i32 72, i32 80, i32 744}
!9 = !{i32 88, i32 96, i32 792}
!10 = !{i32 104, i32 112, i32 840}
!11 = !{i32 120, i32 128, i32 888}
!12 = !{i32 136, i32 144, i32 936}
!13 = !{i32 152, i32 160, i32 960}
!14 = !{i32 168, i32 176, i32 984}
!15 = !{i32 184, i32 192, i32 1008}
!16 = !{i32 200, i32 208, i32 1032}
!17 = !{i32 216, i32 224, i32 1056}
!18 = !{i32 232, i32 240, i32 1080}
!19 = !{i32 248, i32 256, i32 1104}
!20 = !{i32 264, i32 272, i32 1128}
!21 = !{i32 280, i32 288, i32 1152}
!22 = !{i32 296, i32 304, i32 1176}
!23 = !{i32 328, i32 336, i32 1200}
!24 = !{i32 360, i32 368, i32 1224}
!25 = !{i32 392, i32 400, i32 1248}
!26 = !{i32 440, i32 448, i32 1272}
!27 = !{i32 488, i32 496, i32 1296}
!28 = !{i32 536, i32 544, i32 1320}
!29 = !{i32 568, i32 576, i32 1344}
!30 = !{i32 616, i32 624, i32 1368}
!31 = !{i32 664, i32 672, i32 1392}
!32 = !{i32 728, i32 736, i32 1416}
!33 = !{i32 808, i32 816, i32 1440}
!34 = !{i32 888, i32 896, i32 1464}
!35 = !{i32 1000, i32 1008, i32 1488}
!36 = !{i32 1080, i32 1088, i32 1512}
!37 = !{i32 1160, i32 1168, i32 1536}
!38 = !{i32 1240, i32 1248, i32 1560}
!39 = !{i32 1352, i32 1360, i32 1584}
!40 = !{i32 1480, i32 1488, i32 1608}
!41 = !{i32 1624, i32 1632, i32 1632}
!42 = !{i32 1800, i32 1808, i32 1656}
!43 = !{i32 2024, i32 2032, i32 1680}
