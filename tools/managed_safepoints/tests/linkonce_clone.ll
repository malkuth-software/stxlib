; A direct call to a linkonce_odr definition goes to an internal copy that
; the pass instruments, so the linker's choice of another unit's copy (which
; may be uninstrumented) cannot bypass the profile. The original is left as
; it was.
target triple = "x86_64-unknown-linux-gnu"

define linkonce_odr i32 @twice(i32 %x) {
entry:
  %y = shl i32 %x, 1
  ret i32 %y
}

define i32 @user(i32 %x) {
entry:
  %r = call i32 @twice(i32 %x)
  ret i32 %r
}

; CHECK-LABEL: define linkonce_odr i32 @twice(i32 %x) {
; CHECK-LABEL: @user(i32 %x) #0 section "stxlib_managed_text"
; CHECK-NOT: stxlib.depth
; CHECK: %r = call i32 @twice.stxlib_managed(i32 %x)
; CHECK-LABEL: define internal i32 @twice.stxlib_managed(i32 %x) unnamed_addr #0 section "stxlib_managed_text"
; CHECK: ret i32 %y
