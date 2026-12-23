; A loop around a polled loop is polled too: the inner loop's bound is
; unknown (strip-mined), and the outer loop is polled at its latch, so an
; inner loop that runs short of one strip still meets a poll per outer
; iteration.
target triple = "x86_64-unknown-linux-gnu"

define void @rows(ptr %a, ptr %lengths, i64 %rows) {
entry:
  %any = icmp ugt i64 %rows, 0
  br i1 %any, label %outer, label %exit

outer:
  %row = phi i64 [ 0, %entry ], [ %row.next, %outer.latch ]
  %lp = getelementptr inbounds i64, ptr %lengths, i64 %row
  %n = load i64, ptr %lp, align 8
  %some = icmp ugt i64 %n, 0
  br i1 %some, label %inner.preheader, label %outer.latch

inner.preheader:
  br label %inner

inner:
  %i = phi i64 [ 0, %inner.preheader ], [ %i.next, %inner ]
  %p = getelementptr inbounds i32, ptr %a, i64 %i
  store i32 0, ptr %p, align 4
  %i.next = add nuw i64 %i, 1
  %more = icmp ult i64 %i.next, %n
  br i1 %more, label %inner, label %inner.exit

inner.exit:
  br label %outer.latch

outer.latch:
  %row.next = add nuw i64 %row, 1
  %more.rows = icmp ult i64 %row.next, %rows
  br i1 %more.rows, label %outer, label %exit

exit:
  ret void
}

; CHECK-LABEL: @rows(ptr %a, ptr %lengths, i64 %rows)
; CHECK: %stxlib.strip.end = phi i64
; CHECK: stxlib.strip.refill:
; CHECK: call void @stxlib_managed_poll_slow()
; CHECK: outer.latch:
; CHECK: = load atomic i32, ptr %stxlib.words monotonic, align 4
; CHECK: call void @stxlib_managed_poll_slow()
; CHECK: br i1 %more.rows, label %outer, label %exit
