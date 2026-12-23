; A function that calls polls at its entry, after its static allocas; the
; call goes to a definition the module owns exactly, so it is not
; bracketed. A leaf function without loops gets nothing but the mark.
target triple = "x86_64-unknown-linux-gnu"

define i32 @leaf(i32 %x) {
entry:
  %y = mul i32 %x, 3
  ret i32 %y
}

define i32 @caller(i32 %x) {
entry:
  %slot = alloca i32, align 4
  store i32 %x, ptr %slot, align 4
  %v = load i32, ptr %slot, align 4
  %r = call i32 @leaf(i32 %v)
  ret i32 %r
}

; CHECK-LABEL: @leaf(i32 %x) #0 section "stxlib_managed_text"
; CHECK-NOT: stxlib.words
; CHECK: ret i32 %y
; CHECK-LABEL: @caller(i32 %x) #0 section "stxlib_managed_text"
; CHECK-NEXT: entry:
; CHECK-NEXT: %slot = alloca i32, align 4
; CHECK-NEXT: %stxlib.words = call align 16 ptr @llvm.threadlocal.address.p0(ptr align 16 @stxlib_managed_poll_words)
; CHECK-NEXT: %stxlib.condemn = load atomic i32, ptr %stxlib.words monotonic, align 4
; CHECK: call void @stxlib_managed_poll_slow()
; CHECK-NOT: stxlib.depth
; CHECK: %r = call i32 @leaf(i32 %v)
; CHECK-NOT: stxlib.depth
; CHECK: ret i32 %r
