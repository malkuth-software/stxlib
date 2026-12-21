; A call that must be bracketed and may unwind (an invoke) is refused: the
; profile needs -fno-exceptions (STXC-EXC).
target triple = "x86_64-unknown-linux-gnu"

declare void @ext()
declare i32 @__gxx_personality_v0(...)

define void @f() personality ptr @__gxx_personality_v0 {
entry:
  invoke void @ext()
          to label %done unwind label %pad

done:
  ret void

pad:
  %landing = landingpad { ptr, i32 }
          cleanup
  resume { ptr, i32 } %landing
}

; EXPECT-ERROR: build the content with -fno-exceptions
