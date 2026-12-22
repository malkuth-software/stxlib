# STXlib's exception runtime

One runtime for C++ exceptions on every platform: throwing, searching,
unwinding, `std::exception_ptr`, `std::uncaught_exceptions` and
`std::terminate`. It replaces the funclet runtime on Windows
(`../windows/msvc_runtime`, "To delete"), and libc++abi's exception members
and libunwind elsewhere.

## What it promises

- One thrown object per `throw`, counted, never copied. `std::exception_ptr`
  is one pointer to it. It carries the trace of its first throw.
- A search first, an unwinding second. When no handler of ours takes an
  exception, when the search meets a frame that is not ours, or when a frame
  of ours cannot be read, the program stops with a report naming the reason,
  the type and the trace, and the whole stack is still in place. The three
  reasons read differently.
- An exception crosses our modules and no others.
- A throw works when the heap is exhausted (`reserve.hpp`).

A function declared noexcept is a handler to the compiler's tables, so an
exception that reaches one unwinds to it before the program stops. Its report
still has the type and the trace of the throw.

## Where it is used

`selection.hpp` decides, and nothing else. On Windows the compiler's target
does: `<arch>-stx-windows-msvc`. On macOS (arm64) and Linux (x86-64, arm64)
it is used where the toolchain links the C++ runtime from static archives,
because only there can an archive's member be left out of the link.

## The files

| Files | What they do |
| --- | --- |
| `runtime.hpp`, `core.cpp`, `reserve.hpp`, `catch_table.cpp`, `reading.hpp`, `guarded.cpp` | The runtime itself, the same everywhere. `guarded.cpp` is compiled with exceptions, so that one thrown out of a destructor stops the program |
| `entries_arm64.S`, `entries_x64.S`, `entries.h` | The calls that need their caller's registers, and the jump into a landing pad |
| `types_microsoft.cpp`, `symbols_microsoft.cpp`, `copied_microsoft.cpp`, `module_mark.hpp`, `host_windows.cpp`, `frames_windows.cpp`, `step_windows_x64.cpp`, `step_windows_arm64.cpp` | Windows: ThrowInfo matching, the compiler's names, TLS and storage, `.pdata` and `.xdata` |
| `types_itanium.cpp`, `symbols_itanium.cpp`, `outside_walk.cpp`, `host_posix.cpp`, `dwarf_frames.cpp`, `frames_macos.cpp`, `frames_elf.cpp` | macOS and Linux: `type_info` matching, the `__cxa_*` and `_Unwind_*` names, `.eh_frame`, compact unwind |

## Which modules are ours

The module that holds the runtime always is: the linker names it, so it is
right in a program, and in a library of ours under a program written in
another language. Any other module:

- Windows: every image of ours carries a mark (`module_mark.hpp`) and may
  link its own static copy of this runtime. In a program of ours, every
  marked image is ours, and all copies use the program's thread records and
  storage (`runtime.hpp`, `ProcessRuntime`), so an exception crosses between
  them. In another toolchain's program, a marked image is ours only when it
  reaches this very copy (the shared runtime); two libraries with a static
  copy each are foreign to each other.
- macOS and Linux: a module is ours when it links the shared `stxlib_state`
  that holds this runtime. Where `stxlib_state` is static, each module has a
  runtime of its own, and they are foreign to each other.

Nothing is registered. Each walk asks the loader, so modules loaded and
unloaded later, and walks on other threads, need no care: a module with a
frame on the stack cannot be unloaded.

## Other runtimes' exceptions

- Windows. System faults and another toolchain's exceptions pass our frames
  by: our personality takes none and runs nothing. One C++ exception thrown
  by another runtime straight into our code stops the program in its search.
- macOS. An Objective-C exception is carried by the system's unwinder, which
  asks our `__gxx_personality_v0`: cleanups run, `catch (...)` takes it, a
  C++ type does not, and a noexcept function stops with a report. A frame of
  Objective-C++ names `__objc_personality_v0`; our walk reads its table as our
  own, so a C++ exception runs its cleanups and reaches its C++ catches and
  its `@catch (...)`. This runtime defines that routine too: it answers for
  our exceptions, which an `@finally` or `@throw` gives to the system's
  unwinder, and passes the system's own on. When the system's runtime ends or rethrows an exception
  of ours, `Header::release` and the system's unwinder keep the count right.
- Linux. A foreign C++ exception stops the program in its search. glibc's
  thread cancellation unwinds our frames and lands in `catch (...)`, as with
  libstdc++; STXlib's gate ends the program there with its own message.

## Limits

- arm64 Windows functions over one megabyte are split into several unwind
  entries, and only the last holds the catch table: a function of that size
  with a handler or a cleanup is reported as one without an unwind entry.
- Class hierarchies deeper than 64 levels stop the search with a report.
- DWARF expressions: the operations compilers emit for a frame's registers.
- Prologues and epilogues are not interpreted. Every address the walk sees
  is a return address, which lies in neither.
- Windows' hardware shadow stacks are not adjusted; an image that runs under
  them cannot use this runtime.

## Tests

`tests/exceptions`: one program with one expected output for all platforms
(meant to pass on the stock runtimes too), its modes that stop, and the reserve.
`tests/msvc_runtime` runs them on Windows with the older cases.
`objective_c.mm` is macOS's: `NSException` through C++, C++ through Objective-C++.

## Sources

Written from these documents and from STXlib's own prototype of 2026-12; no
code of LLVM, GCC or Microsoft is copied.

- Itanium C++ ABI: Exception Handling (levels I and II), and the ABI's
  `type_info` classes.
- LSB Core 5.0, "Exception Frames"; DWARF 5, sections 6.4 and 2.5.
- Apple's `<mach-o/compact_unwind_encoding.h>` (the format it documents).
- Microsoft Learn: "x64 exception handling", "ARM64 exception handling",
  "PE Format", "x64 calling convention".
- System V ABI, x86-64 supplement; Procedure Call Standard for the Arm
  64-bit Architecture.
- LLVM 23.1.7, read for what the compiler emits and which archive member
  defines which name: `clang/lib/CodeGen/ItaniumCXXABI.cpp`,
  `llvm/lib/MC/MCWin64EH.cpp`, `llvm/include/llvm/Support/Win64EH.h`,
  `llvm/lib/Target/AArch64/AArch64FrameLowering.cpp`, `libcxxabi/src`,
  `libunwind/src/UnwindLevel1.c`, and libc++'s `exception_pointer_cxxabi.ipp`
  for the calls it makes.
