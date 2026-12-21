; Mach-O: the instrumented section is __TEXT,__stxmanaged, bounded by the
; linker's section$start and section$end symbols.
target triple = "arm64-apple-macosx15.0.0"

declare void @ext()

define void @f() {
entry:
  call void @ext()
  ret void
}

; CHECK: @"\01section$start$__TEXT$__stxmanaged" = external constant i8
; CHECK: @"\01section$end$__TEXT$__stxmanaged" = external constant i8
; CHECK-LABEL: @f() #0 section "__TEXT,__stxmanaged,regular,pure_instructions"
; CHECK: ptrtoint (ptr @"\01section$start$__TEXT$__stxmanaged" to i64)
; CHECK: call void @ext()
