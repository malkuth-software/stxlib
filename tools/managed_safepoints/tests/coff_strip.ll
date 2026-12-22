; COFF: the record prologue splits the entry block; when the entry block is
; a strip-mined loop's preheader, the strip's first end is computed in the
; block that now enters the loop, and the header's phis name it.
; OPTIONS: -managed-safepoints-interval=800
target triple = "x86_64-pc-windows-msvc"

define void @bump(ptr %a, i64 %n) {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %p = getelementptr inbounds i32, ptr %a, i64 %i
  %v = load i32, ptr %p, align 4
  %w = add i32 %v, 1
  store i32 %w, ptr %p, align 4
  %i.next = add nuw i64 %i, 1
  %more = icmp ult i64 %i.next, %n
  br i1 %more, label %loop, label %done

done:
  ret void
}

; CHECK-LABEL: @bump(ptr %a, i64 %n)
; CHECK: %stxlib.words.unset = icmp eq ptr %stxlib.words.at, null
; CHECK: %stxlib.words = phi ptr [ %stxlib.words.at, %entry ]
; CHECK-NOT: %entry ]
; CHECK: %stxlib.strip.first = select i1
; CHECK: loop:
; CHECK-NEXT: %stxlib.strip.end = phi i64 [ %stxlib.strip.first,
; CHECK: stxlib.strip.refill:
; CHECK-NEXT: %stxlib.condemn = load atomic i32, ptr %stxlib.words monotonic, align 4
