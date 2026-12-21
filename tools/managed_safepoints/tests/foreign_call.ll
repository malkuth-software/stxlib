; A call to a declaration is checked against this module's instrumented
; section (ELF: the linker's __start_ and __stop_ symbols): outside it the
; foreign depth rises by one around the call, and a poll follows the
; return.
target triple = "x86_64-unknown-linux-gnu"

declare void @ext(i32)

define void @f() {
entry:
  call void @ext(i32 7)
  ret void
}

; CHECK: @__start_stxlib_managed_text = external hidden constant i8
; CHECK: @__stop_stxlib_managed_text = external hidden constant i8
; CHECK-LABEL: @f() #0 section "stxlib_managed_text"
; CHECK: call void @stxlib_managed_poll_slow()
; CHECK: %stxlib.above = icmp uge i64 ptrtoint (ptr @ext to i64), ptrtoint (ptr @__start_stxlib_managed_text to i64)
; CHECK: %stxlib.below = icmp ult i64 ptrtoint (ptr @ext to i64), ptrtoint (ptr @__stop_stxlib_managed_text to i64)
; CHECK: %stxlib.step = zext i1 %stxlib.outside to i32
; CHECK: %stxlib.depth.word = getelementptr inbounds i8, ptr %stxlib.words, i64 4
; CHECK: %stxlib.depth = load atomic i32, ptr %stxlib.depth.word monotonic, align 4
; CHECK: %stxlib.depth.in = add i32 %stxlib.depth, %stxlib.step
; CHECK: store atomic i32 %stxlib.depth.in, ptr %stxlib.depth.word monotonic, align 4
; CHECK-NEXT: call void @ext(i32 7)
; CHECK: %stxlib.depth.out = sub i32 %stxlib.depth.back, %stxlib.step
; CHECK: store atomic i32 %stxlib.depth.out
; CHECK: load atomic i32, ptr %stxlib.words monotonic
; CHECK: call void @stxlib_managed_poll_slow()
; CHECK: ret void
