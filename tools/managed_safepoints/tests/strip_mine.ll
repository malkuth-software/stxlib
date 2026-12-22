; An innermost loop without calls, counted by an induction variable against
; an unknown bound, is strip-mined: the strip's own compare is the only
; branch inside it, and the poll runs once per strip (interval 800 over a
; body of 8 instructions: strips of 100).
; OPTIONS: -managed-safepoints-interval=800
target triple = "x86_64-unknown-linux-gnu"

define void @bump(ptr %a, i64 %n) {
entry:
  %any = icmp ugt i64 %n, 0
  br i1 %any, label %preheader, label %exit

preheader:
  br label %loop

loop:
  %i = phi i64 [ 0, %preheader ], [ %i.next, %loop ]
  %p = getelementptr inbounds i32, ptr %a, i64 %i
  %v = load i32, ptr %p, align 4
  %w = add i32 %v, 1
  store i32 %w, ptr %p, align 4
  %i.next = add nuw i64 %i, 1
  %more = icmp ult i64 %i.next, %n
  br i1 %more, label %loop, label %done

done:
  br label %exit

exit:
  ret void
}

; CHECK-LABEL: @bump(ptr %a, i64 %n) #0 section "stxlib_managed_text"
; CHECK: preheader:
; CHECK: icmp ugt i64 %stxlib.strip.remaining, 100
; CHECK: %stxlib.strip.first = select i1
; CHECK: br label %loop
; CHECK: loop:
; CHECK-NEXT: %stxlib.strip.end = phi i64 [ %stxlib.strip.first, %preheader ], [ %stxlib.strip.end, %loop ]
; CHECK-NOT: load atomic
; CHECK: %stxlib.strip.inner = icmp ne i64 %i.next, %stxlib.strip.end
; CHECK-NEXT: br i1 %stxlib.strip.inner, label %loop, label %stxlib.strip.next
; CHECK: stxlib.strip.next:
; CHECK-NEXT: br i1 %more, label %stxlib.strip.refill, label %done
; CHECK: stxlib.strip.refill:
; CHECK-NEXT: %stxlib.condemn = load atomic i32, ptr %stxlib.words monotonic, align 4
; CHECK: call void @stxlib_managed_poll_slow()
; CHECK: %stxlib.strip.again = select i1
; CHECK: br label %loop
