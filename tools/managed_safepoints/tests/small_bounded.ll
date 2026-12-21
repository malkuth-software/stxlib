; A loop scalar evolution bounds (eight trips) whose work stays within the
; interval gets no poll, and its leaf function no record address at all.
target triple = "x86_64-unknown-linux-gnu"

define i32 @sum8(ptr %a) {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %s = phi i32 [ 0, %entry ], [ %s.next, %loop ]
  %p = getelementptr inbounds i32, ptr %a, i64 %i
  %v = load i32, ptr %p, align 4
  %s.next = add i32 %s, %v
  %i.next = add nuw nsw i64 %i, 1
  %more = icmp ult i64 %i.next, 8
  br i1 %more, label %loop, label %exit

exit:
  ret i32 %s.next
}

; CHECK-LABEL: @sum8(ptr %a) #0 section "stxlib_managed_text"
; CHECK-NOT: stxlib.words
; CHECK-NOT: stxlib_managed_poll_slow
; CHECK: ret i32 %s.next
