; Full LTO's merged module: the tagged function (from a profiled unit) is
; instrumented at the end of the LTO pipeline; the untagged one (from a
; unit the profile did not compile) is not, and a call to it is foreign.
; PIPELINE: lto<O2>
target triple = "x86_64-unknown-linux-gnu"

define void @plain(ptr %list) noinline {
entry:
  br label %loop

loop:
  %node = phi ptr [ %list, %entry ], [ %next, %loop ]
  %next = load volatile ptr, ptr %node, align 8
  %done = icmp eq ptr %next, null
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

define void @f(ptr %list) #0 {
entry:
  call void @plain(ptr %list)
  ret void
}

attributes #0 = { "stxlib-managed-pending" }

; CHECK-LABEL: @plain(ptr nofree captures(address) %list) local_unnamed_addr #0 {
; CHECK-NOT: stxlib_managed_poll_slow
; CHECK: ret void
; CHECK-LABEL: @f(ptr nofree captures(address) %list) local_unnamed_addr #1 section "stxlib_managed_text"
; CHECK: %stxlib.depth.in = add i32 %stxlib.depth, 1
; CHECK: call void @plain(ptr %list)
; CHECK: %stxlib.depth.out = sub i32 %stxlib.depth.back, 1
; CHECK-NOT: stxlib-managed-pending
