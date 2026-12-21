; ThinLTO's backend after a pre-link pipeline that instrumented: the
; backend adds nothing (one record address, one entry poll, as the unit
; came), and does not take a function without the tag (g, from a unit the
; profile did not compile) for profiled code.
; PIPELINE: thinlto<O2>
target triple = "x86_64-unknown-linux-gnu"

@stxlib_managed_poll_words = external thread_local global [16 x i8], align 16

declare void @ext(i32)
declare void @stxlib_managed_poll_slow() #1

define void @f(i32 %x) #0 section "stxlib_managed_text" {
entry:
  %stxlib.words = call ptr @llvm.threadlocal.address.p0(ptr @stxlib_managed_poll_words)
  %stxlib.condemn = load atomic i32, ptr %stxlib.words monotonic, align 4
  %stxlib.condemned = icmp ne i32 %stxlib.condemn, 0
  br i1 %stxlib.condemned, label %slow, label %go

slow:
  call void @stxlib_managed_poll_slow() #1
  br label %go

go:
  call void @ext(i32 %x)
  ret void
}

define void @g(ptr %list) {
entry:
  br label %loop

loop:
  %node = phi ptr [ %list, %entry ], [ %next, %loop ]
  %next = load ptr, ptr %node, align 8
  %done = icmp eq ptr %next, null
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

declare ptr @llvm.threadlocal.address.p0(ptr)

attributes #0 = { "stxlib-managed"="1" }
attributes #1 = { cold nounwind }

; CHECK-LABEL: @f(i32 %x)
; CHECK: @llvm.threadlocal.address.p0(ptr @stxlib_managed_poll_words)
; CHECK-NOT: @llvm.threadlocal.address.p0
; CHECK: call void @stxlib_managed_poll_slow()
; CHECK-NOT: call void @stxlib_managed_poll_slow()
; CHECK-LABEL: @g(ptr
; CHECK-NOT: stxlib
; CHECK: ret void
