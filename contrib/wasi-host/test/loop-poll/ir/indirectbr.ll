; A block whose terminator cannot be split leaves both loops of a nest by
; backward edges: the polls go at the head of each header.
target triple = "wasm32-unknown-wasip1"

; CHECK-LABEL: define i64 @indirect(
; CHECK: {{^}}h1:
; CHECK: load i32, ptr @jl_wasm_loop_budget
; CHECK: {{^}}h2:
; CHECK: load i32, ptr @jl_wasm_loop_budget
; CHECK: {{^}}l:
; CHECK-NOT: jl_wasm_loop_budget
; CHECK: indirectbr ptr %addr, [label %h1, label %h2, label %exit]
define i64 @indirect(i64 %n) {
entry:
  br label %h1

h1:
  %a = phi i64 [ 0, %entry ], [ %x, %l ]
  br label %h2

h2:
  %b = phi i64 [ %a, %h1 ], [ %x, %l ]
  br label %l

l:
  %x = add i64 %b, 1
  %r = urem i64 %x, 5
  %inner = icmp ne i64 %r, 0
  %done = icmp uge i64 %x, %n
  %back = select i1 %inner, ptr blockaddress(@indirect, %h2), ptr blockaddress(@indirect, %h1)
  %addr = select i1 %done, ptr blockaddress(@indirect, %exit), ptr %back
  indirectbr ptr %addr, [label %h1, label %h2, label %exit]

exit:
  ret i64 %x
}
