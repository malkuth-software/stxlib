; Full LTO under --managed-safepoints-lto=backend: the pre-link pipeline
; only tags the unit's definitions; nothing is instrumented before the
; link.
; OPTIONS: -managed-safepoints-lto=backend
; PIPELINE: lto-pre-link<O2>
target triple = "x86_64-unknown-linux-gnu"

declare void @ext(i32)

define void @f(i32 %x) {
entry:
  call void @ext(i32 %x)
  ret void
}

; CHECK-NOT: stxlib_managed_poll_slow
; CHECK-NOT: stxlib_managed_text
; CHECK: "stxlib-managed-pending"
