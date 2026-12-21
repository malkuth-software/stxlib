; An indirect call is checked by its target at run time: a target inside
; this module's instrumented section is a plain call, any other raises the
; foreign depth.
target triple = "x86_64-unknown-linux-gnu"

define void @run(ptr %callback) {
entry:
  call void %callback()
  ret void
}

; CHECK-LABEL: @run(ptr %callback) #0 section "stxlib_managed_text"
; CHECK: %stxlib.target = ptrtoint ptr %callback to i64
; CHECK-NEXT: %stxlib.above = icmp uge i64 %stxlib.target, ptrtoint (ptr @__start_stxlib_managed_text to i64)
; CHECK-NEXT: %stxlib.below = icmp ult i64 %stxlib.target, ptrtoint (ptr @__stop_stxlib_managed_text to i64)
; CHECK-NEXT: %stxlib.inside = and i1 %stxlib.above, %stxlib.below
; CHECK-NEXT: %stxlib.outside = xor i1 %stxlib.inside, true
; CHECK-NEXT: %stxlib.step = zext i1 %stxlib.outside to i32
; CHECK: call void %callback()
; CHECK: %stxlib.depth.out = sub i32 %stxlib.depth.back, %stxlib.step
