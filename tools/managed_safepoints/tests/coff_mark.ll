; COFF: instrumented code goes to .text$stxmanaged_m, between two one-byte
; markers in .text$stxmanaged_a and .text$stxmanaged_z (comdat any, one
; pair per image; different bytes, so identical-code folding keeps both).
target triple = "x86_64-pc-windows-msvc"

declare void @ext()

define void @f() {
entry:
  call void @ext()
  ret void
}

; CHECK: $__stxlib_managed_begin = comdat any
; CHECK: $__stxlib_managed_end = comdat any
; CHECK: @__stxlib_managed_begin = linkonce_odr constant i8 -91, section ".text$stxmanaged_a", comdat
; CHECK: @__stxlib_managed_end = linkonce_odr constant i8 90, section ".text$stxmanaged_z", comdat
; CHECK-LABEL: @f() #0 section ".text$stxmanaged_m"
; CHECK: ptrtoint (ptr @__stxlib_managed_begin to i64)
; CHECK: call void @ext()
