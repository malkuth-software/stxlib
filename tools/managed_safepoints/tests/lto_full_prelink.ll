; Full LTO, --managed-safepoints-lto=prelink (the default): the pre-link
; pipeline instruments, and the LTO pipeline finds nothing left to do.
; PIPELINE: lto-pre-link<O2>,lto<O2>
target triple = "x86_64-unknown-linux-gnu"

declare void @ext(i32)

define void @f(i32 %x) {
entry:
  call void @ext(i32 %x)
  ret void
}

; CHECK-LABEL: @f(i32 %x)
; CHECK: @llvm.threadlocal.address.p0(ptr align 16 @stxlib_managed_poll_words)
; CHECK-NOT: @llvm.threadlocal.address.p0
; CHECK: call void @stxlib_managed_poll_slow()
; CHECK: call void @ext(i32 %x)
; CHECK-NOT: stxlib-managed-pending
