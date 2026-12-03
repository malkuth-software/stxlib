# The boundary: gates, shadow frames and trampolines

Headers: `boundary.hpp` (everything below in one include), `gate.hpp`,
`shadow.hpp`, `trampoline.hpp`, `debugger_anchor.hpp`, with `callback.hpp`
([callbacks](callables-and-relocation.md)) and `error.hpp`
([error records](vocabulary.md#results-and-failures)). Tests:
`tests/gate_tests.cpp`, `tests/gate_no_exceptions_tests.cpp`.

STXlib's rule is that native unwinding never crosses a boundary in either
direction: a failure crosses as an error record we own. These headers are
how that rule is kept.

## Gates (`gate.hpp`)

Gates are the only places STXlib-based code catches exceptions.

- `call_gate(operation, target, arguments...)`: for a boundary that
  recovers (a C ABI slot, a trampoline entry, a call into the host's C++
  library). It calls a target that returns `OperationStatus` or
  `OperationResult`, and turns an exception that leaves the target into an
  error record for `operation`, returned as that type's failure. Unwinding
  runs only on the caller's side, never past the gate.
- `call_gate_classified`: the same, with the consumer's policy for its own
  exception types tried first.
- `call_as_result` and `call_as_result_classified`: the same, for a target
  that returns a plain value or nothing.
- A thread cancellation or `pthread_exit` that unwinds into a gate fails
  fast; it is never turned into a result.

## Shadow frames (`shadow.hpp`)

`in_shadow_frame(operation, first, second, target, arguments...)` pushes a
logical frame (an operation name and two numbers it defines, such as a table
and a slot) on the calling thread's shadow stack, calls the target and pops
the frame on every way out. Every gate opens one. A frame left without being
marked closed is being left by an exception, detected without asking the
C++ runtime, so it works whichever module threw. The error record of a
failure a gate records refers to the captured logical frames and native
trace. The stack holds `shadow_frame_capacity` frames; deeper ones are
counted, not recorded.

## Trampolines (`trampoline.hpp`)

How a foreign caller (an operating-system callback, a C library's callback,
a C ABI client's table) reaches one of our targets through a function
pointer and a context pointer, and how that reach is taken away again.

- The foreign side holds a `TrampolineHandle` as its context. An invocation
  is refused with `stale_identity` when the slot has been reissued, with
  `revoked` once the handle is revoked, and with `limit_exceeded` past
  `trampoline_nesting_limit` nested invocations on the thread.
- The target is called through a gate, so no exception unwinds into the
  foreign caller.
- `revoke(handle)` from another thread stops new invocations at once and
  returns "completed" only after every running invocation has left; from
  inside an invocation of the same handle it stops new ones without waiting
  for itself.

## The debugger anchor (`debugger_anchor.hpp`)

Where a debugger finds every thread's logical stack without symbols, in a
stripped release build too: one descriptor in a section named `.stxshdw`
(the same name on PE, ELF and Mach-O) and a fixed registry of live threads,
claimed and cleared lock-free without allocation. GUI.Forms' Visual Studio
filter reads it to show logical frames in C# stack traces. Nothing here is
called; it describes memory.

## Limits

- Release builds of STXlib's own code use no exceptions; a gate exists for
  code compiled with them (consumers, and the gate templates instantiated in
  their translation units).
- No guard runs for a `longjmp` or a callback that never returns: every
  callback contract says "must not longjmp out".
