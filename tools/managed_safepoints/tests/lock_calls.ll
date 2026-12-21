; A host lock taken through a known call counts in foreign_locks (offset 8)
; while it is held, so no poll acts then: one up when pthread_mutex_lock
; returns 0, one down (never below zero) after pthread_mutex_unlock.
target triple = "x86_64-unknown-linux-gnu"

declare i32 @pthread_mutex_lock(ptr)
declare i32 @pthread_mutex_unlock(ptr)

define void @guarded(ptr %mutex, ptr %value) {
entry:
  %taken = call i32 @pthread_mutex_lock(ptr %mutex)
  store i32 1, ptr %value, align 4
  %given = call i32 @pthread_mutex_unlock(ptr %mutex)
  ret void
}

; CHECK-LABEL: @guarded(ptr %mutex, ptr %value)
; CHECK: %taken = call i32 @pthread_mutex_lock(ptr %mutex)
; CHECK: %stxlib.depth.out = sub i32
; CHECK: %stxlib.locks.word = getelementptr inbounds i8, ptr %stxlib.words, i64 8
; CHECK: %stxlib.locked = icmp eq i32 %taken, 0
; CHECK: %stxlib.locked.count = zext i1 %stxlib.locked to i32
; CHECK: %stxlib.locks.in = add i32 %stxlib.locks, %stxlib.locked.count
; CHECK: store atomic i32 %stxlib.locks.in
; CHECK: store i32 1, ptr %value, align 4
; CHECK: %given = call i32 @pthread_mutex_unlock(ptr %mutex)
; CHECK: %stxlib.locks.any = icmp ne i32
; CHECK: %stxlib.locks.down = zext i1 %stxlib.locks.any to i32
; CHECK: %stxlib.locks.out = sub i32
; CHECK: ret void
