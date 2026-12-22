; STXlib's own functions decide their safe points themselves: a call to one
; (Itanium names in namespace stxlib, const members included, and the C
; names stxlib_*) is not bracketed. The calling function still polls at its
; entry.
target triple = "x86_64-unknown-linux-gnu"

declare void @_ZN6stxlib4waitEv()
declare i32 @_ZNK6stxlib4View5countEv(ptr)
declare void @stxlib_heartbeat()

define i32 @content(ptr %view) {
entry:
  call void @_ZN6stxlib4waitEv()
  %n = call i32 @_ZNK6stxlib4View5countEv(ptr %view)
  call void @stxlib_heartbeat()
  ret i32 %n
}

; CHECK-LABEL: @content(ptr %view) #0 section "stxlib_managed_text"
; CHECK: call void @stxlib_managed_poll_slow()
; CHECK-NOT: stxlib.depth
; CHECK-NOT: __start_stxlib_managed_text
; CHECK: ret i32 %n
