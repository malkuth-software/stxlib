; ThinLTO under --managed-safepoints-lto=backend: the unit came from its
; pre-link pipeline tagged, and the backend instruments it.
; PIPELINE: thinlto<O2>
target triple = "x86_64-unknown-linux-gnu"

declare void @ext(i32)

define void @f(i32 %x) #0 {
entry:
  call void @ext(i32 %x)
  ret void
}

attributes #0 = { "stxlib-managed-pending" }

; CHECK-LABEL: @f(i32 %x) local_unnamed_addr #0 section "stxlib_managed_text"
; CHECK: call void @stxlib_managed_poll_slow()
; CHECK: call void @ext(i32 %x)
; CHECK: "stxlib-managed"="1"
; CHECK-NOT: stxlib-managed-pending
