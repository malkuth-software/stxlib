; A declared cancellation boundary (STXLIB_MANAGED_BOUNDARY, an annotate
; attribute clang records in llvm.global.annotations) is not instrumented,
; never inlined, and every call to it raises the foreign depth by one, so
; no poll acts inside it.
target triple = "x86_64-unknown-linux-gnu"

@.boundary = private unnamed_addr constant [24 x i8] c"stxlib.managed.boundary\00", section "llvm.metadata"
@.file = private unnamed_addr constant [8 x i8] c"test.cc\00", section "llvm.metadata"
@llvm.global.annotations = appending global [1 x { ptr, ptr, ptr, i32, ptr }] [{ ptr, ptr, ptr, i32, ptr } { ptr @transaction, ptr @.boundary, ptr @.file, i32 3, ptr null }], section "llvm.metadata"

define void @transaction(ptr %list) {
entry:
  br label %loop

loop:
  %node = phi ptr [ %list, %entry ], [ %next, %loop ]
  %next = load ptr, ptr %node, align 8
  %done = icmp eq ptr %next, null
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

define void @outer(ptr %list) {
entry:
  call void @transaction(ptr %list)
  ret void
}

; CHECK-LABEL: define void @transaction(ptr %list) #0 {
; CHECK-NOT: stxlib_managed_poll_slow
; CHECK-LABEL: @outer(ptr %list) #1 section "stxlib_managed_text"
; CHECK-NOT: stxlib.step
; CHECK: %stxlib.depth.in = add i32 %stxlib.depth, 1
; CHECK: call void @transaction(ptr %list)
; CHECK: %stxlib.depth.out = sub i32 %stxlib.depth.back, 1
; CHECK: attributes #0 = { noinline "stxlib-managed-boundary" }
