; The interval holds across nested loops: the inner loop (100 trips of a
; small body) stays within it and gets no poll, but the outer loop's 100
; trips of the inner loop's work do not, so the outer loop is polled at its
; latch, once per outer iteration; the inner loop's work counts toward it.
target triple = "x86_64-unknown-linux-gnu"

define i32 @grid(ptr %a) {
entry:
  br label %outer

outer:
  %row = phi i64 [ 0, %entry ], [ %row.next, %outer.latch ]
  %total = phi i32 [ 0, %entry ], [ %sum.out, %outer.latch ]
  br label %inner

inner:
  %column = phi i64 [ 0, %outer ], [ %column.next, %inner ]
  %sum = phi i32 [ %total, %outer ], [ %sum.next, %inner ]
  %index = add i64 %row, %column
  %p = getelementptr inbounds i32, ptr %a, i64 %index
  %v = load i32, ptr %p, align 4
  %sum.next = add i32 %sum, %v
  %column.next = add nuw nsw i64 %column, 1
  %more.columns = icmp ult i64 %column.next, 100
  br i1 %more.columns, label %inner, label %outer.latch

outer.latch:
  %sum.out = phi i32 [ %sum.next, %inner ]
  %row.next = add nuw nsw i64 %row, 1
  %more.rows = icmp ult i64 %row.next, 100
  br i1 %more.rows, label %outer, label %exit

exit:
  ret i32 %sum.out
}

; CHECK-LABEL: @grid(ptr %a)
; CHECK: inner:
; CHECK-NOT: stxlib_managed_poll_slow
; CHECK: outer.latch:
; CHECK: %stxlib.condemn = load atomic i32
; CHECK: call void @stxlib_managed_poll_slow()
; CHECK: br i1 %more.rows, label %outer, label %exit
; CHECK-NOT: stxlib_managed_poll_slow
; CHECK: ret i32 %sum.out
