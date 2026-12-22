; A loop whose trip count nothing bounds (a list walk) is polled before its
; latch's terminator; a leaf function gets no entry poll.
target triple = "x86_64-unknown-linux-gnu"

define i32 @walk(ptr %list) {
entry:
  br label %loop

loop:
  %node = phi ptr [ %list, %entry ], [ %next, %loop ]
  %count = phi i32 [ 0, %entry ], [ %count.next, %loop ]
  %count.next = add i32 %count, 1
  %next = load ptr, ptr %node, align 8
  %done = icmp eq ptr %next, null
  br i1 %done, label %exit, label %loop

exit:
  ret i32 %count.next
}

; CHECK-LABEL: @walk(ptr %list) #0 section "stxlib_managed_text"
; CHECK: %stxlib.words = call align 16 ptr @llvm.threadlocal.address.p0(ptr align 16 @stxlib_managed_poll_words)
; CHECK-NOT: call void @stxlib_managed_poll_slow()
; CHECK: loop:
; CHECK: %next = load ptr, ptr %node
; CHECK: %stxlib.condemn = load atomic i32, ptr %stxlib.words monotonic, align 4
; CHECK: %stxlib.condemned = icmp ne i32 %stxlib.condemn, 0
; CHECK: call void @stxlib_managed_poll_slow() #
; CHECK: br i1 %done, label %exit, label %loop
; CHECK: attributes #0 = { "stxlib-managed"="1" }
