; An irreducible cycle (two entries, which LoopInfo does not see) is polled
; at its header.
target triple = "x86_64-unknown-linux-gnu"

define void @tangle(i1 %a, i1 %b, i1 %c) {
entry:
  br i1 %a, label %left, label %right

left:
  br i1 %b, label %right, label %exit

right:
  br i1 %c, label %left, label %exit

exit:
  ret void
}

; CHECK-LABEL: @tangle(i1 %a, i1 %b, i1 %c) #0 section "stxlib_managed_text"
; CHECK: %stxlib.condemn = load atomic i32, ptr %stxlib.words monotonic, align 4
; CHECK: call void @stxlib_managed_poll_slow()
; CHECK: ret void
