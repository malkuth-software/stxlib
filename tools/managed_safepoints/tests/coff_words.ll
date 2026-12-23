; COFF (managed_poll.hpp abi_version 2): no module shares a thread-local
; record with stxlib_state, so a function reaches the record through its
; module's own pointer, stxlib_managed_poll_words_at (dso_local), set on the
; thread's first use by a cold call to stxlib_managed_poll_resolve. The
; sequence runs once at the entry, after the static allocas; every poll and
; bracket then uses the phi at the v1 offsets.
target triple = "x86_64-pc-windows-msvc"

declare void @ext(i32)

define void @f(i32 %x) {
entry:
  %slot = alloca i32, align 4
  store i32 %x, ptr %slot, align 4
  call void @ext(i32 %x)
  ret void
}

; CHECK: @stxlib_managed_poll_words_at = external dso_local thread_local global ptr, align 8
; CHECK-NOT: @stxlib_managed_poll_words =
; CHECK-LABEL: @f(i32 %x) #0 section ".text$stxmanaged_m"
; CHECK-NEXT: entry:
; CHECK-NEXT: %slot = alloca i32, align 4
; CHECK-NEXT: %stxlib.words.at.address = call align 8 ptr @llvm.threadlocal.address.p0(ptr align 8 @stxlib_managed_poll_words_at)
; CHECK-NEXT: %stxlib.words.at = load ptr, ptr %stxlib.words.at.address, align 8
; CHECK-NEXT: %stxlib.words.unset = icmp eq ptr %stxlib.words.at, null
; CHECK-NEXT: br i1 %stxlib.words.unset,
; CHECK: %stxlib.words.got = call ptr @stxlib_managed_poll_resolve()
; CHECK: %stxlib.words = phi ptr [ %stxlib.words.at, %entry ], [ %stxlib.words.got,
; CHECK-NEXT: = load atomic i32, ptr %stxlib.words monotonic, align 4
; CHECK: store i32 %x, ptr %slot, align 4
; CHECK: %stxlib.depth.word = getelementptr inbounds i8, ptr %stxlib.words, i32 4
; CHECK: call void @ext(i32 %x)
; CHECK-NOT: stxlib.words.at
; CHECK: ret void
; CHECK: declare dso_local nonnull ptr @stxlib_managed_poll_resolve()
