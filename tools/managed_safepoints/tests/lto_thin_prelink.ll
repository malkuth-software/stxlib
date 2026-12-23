; ThinLTO, --managed-safepoints-lto=prelink (the default): the pre-link
; pipeline instruments the unit at its end, and leaves no tag for the
; backend.
; PIPELINE: thinlto-pre-link<O2>
target triple = "x86_64-unknown-linux-gnu"

declare void @ext(i32)

define void @f(i32 %x) {
entry:
  call void @ext(i32 %x)
  ret void
}

; CHECK-LABEL: @f(i32 %x) local_unnamed_addr #0 section "stxlib_managed_text"
; CHECK: call void @stxlib_managed_poll_slow()
; CHECK: call void @ext(i32 %x)
; CHECK: "stxlib-managed"="1"
; CHECK-NOT: stxlib-managed-pending
