#pragma once

// The interface modules' private surface: the only way code outside
// src/hosted/ reaches the host (AGENTS.md: nothing outside the interface
// modules issues a system call or includes an operating-system header).
//
// One implementation of each function is linked, chosen by the host family
// in CMakeLists.txt:
//   src/hosted/c_library/    the C standard library, the same on every family
//   src/hosted/cxx_runtime/  the C++ runtime's exception interface (Itanium C++ ABI)
//   src/hosted/posix/        POSIX calls shared by macOS, glibc, musl and
//                            FreeBSD; small host differences are #elif
//                            branches there
//   src/hosted/windows/      Win32 and UCRT
// Family directories hold services that differ whole between families
// (A1 platform-rest): macos/ (macOS), linux/ (glibc and musl), freebsd/
// (FreeBSD 15.2), elf/ (the ELF hosts: glibc, musl and FreeBSD), and
// emscripten/ (owner decision 2026-11-15: browsers and Node, over
// Emscripten's musl and the POSIX modules that hold there).
//
// These are the first services, the ones the boundary core needs to report
// and fail. Each is used only where a failure is already being reported, so
// none returns a result: a failed diagnostic write is ignored, by design.

#include "stxlib/detail/early_exit.hpp"
#include "stxlib/types.hpp"
#include <typeinfo> // std::type_info (encoded_type_name)

namespace stxlib::host {

// Writes bytes[0, count) to standard error, retrying interrupted and
// partial writes; stops silently if the stream is closed or fails.
// Allocates nothing.
STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_CANCEL void write_standard_error(const char* bytes, usize count) noexcept;

// Ends the process abnormally, so the host keeps a crash report or core
// where it makes one. No exit handler or static destructor runs.
[[noreturn]] STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_NO_EXIT void end_process_abnormally() noexcept;

// Turns off POSIX thread cancellation for the calling thread for good; on
// Windows, which has none, does nothing. For a path that ends the process
// (fail-fast): a cancellation point reached on it would otherwise unwind
// the thread out of it, so the thread would exit and the process go on
// (audit E, section 4.9).
STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_NO_EXIT void hold_cancellation() noexcept;

// Turns POSIX thread cancellation off for the calling thread and returns
// the previous state; restore_cancellation puts it back. Windows: nothing,
// and 0 (include/stxlib/detail/cancellation.hpp).
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_NO_EXIT int cancellation_off() noexcept;
STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_NO_EXIT void restore_cancellation(int previous) noexcept;

// Offers the processor to another thread (a spin-wait's pause).
STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_NO_EXIT void yield_thread() noexcept;

// Suspends the calling thread for about a millisecond (spin_lock.hpp).
STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_CANCEL void sleep_briefly() noexcept;

// Fills `count` bytes from the host's cryptographic generator; false, with
// the bytes zeroed, when the host cannot (entropy.cpp). Ported from
// stx_auxlib's random::fill_entropy (src/hosted/entropy_<host>.cpp).
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_CANCEL bool fill_entropy(Byte* bytes, usize count) noexcept;

// Flushes the C library's stdout (error false) or stderr (error true), so
// console output keeps its order with printf (console.cpp).
STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_CANCEL void flush_c_stream(bool error) noexcept;

// The C library's atexit (process.cpp). STXlib never calls exit itself
// (AGENTS.md, rule 3).
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_NO_EXIT bool register_at_exit(void (*handler)()) noexcept;

// Writes up to `capacity` return addresses of the calling thread's stack,
// innermost first, starting at the caller of this function's caller or
// deeper; returns how many were written. 0 when the host cannot walk the
// stack. For the shadow records' traces (development builds).
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_NO_EXIT usize capture_return_addresses(uptr* addresses, usize capacity) noexcept;

// As capture_return_addresses, for capture_stack_trace and so for a
// fail-fast report: no allocation and no lock in STXlib's own code on any
// family. On POSIX hosts both are the same walk of the frame-pointer chain,
// bounded by the stack STXlib recorded for the thread on a path that is not
// a failure (state.hpp, ThreadFlags::stack_low), so it asks the host
// nothing; the unwinder (_Unwind_Backtrace) is the fallback where the walk
// cannot run (trace_posix.cpp says where, and what the host's unwinder
// itself does). Windows: RtlCaptureStackBackTrace for both. Emscripten:
// none.
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_NO_EXIT usize capture_report_addresses(uptr* addresses, usize capacity) noexcept;

// The C++ runtime's mangled name of the exception being handled, or null
// when there is none or the runtime cannot say. Called only inside a catch
// handler. The text has static storage (the type's type_info). Absent from
// a build without the exception recorder (STXLIB_EXCEPTIONS OFF).
#if !defined(STXLIB_NO_EXCEPTION_RECORDER)
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_NO_EXIT const char* current_exception_type_name() noexcept;
// The addresses where the exception being handled was first thrown,
// innermost first, and their count: 0 when there is none, or where the C++
// runtime keeps no trace (any but STXlib's own, src/hosted/exceptions).
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_NO_EXIT usize current_exception_trace(uptr* addresses, usize capacity) noexcept;
#endif

// The ABI's own encoded name of `type`, the form demangle_type_name reads:
// the decorated ".?AV...@@" of its TypeDescriptor under the Microsoft C++
// ABI, and type_info::name() (the mangled name) under the Itanium ABI. One
// mechanism on every host, in each ABI's encoding: type_info::name() alone is
// a different form on each (current_exception.cpp).
[[nodiscard]] const char* encoded_type_name(const std::type_info& type) noexcept;

// Demangles the NUL-terminated `mangled` into `output` (cut to `capacity`
// bytes, no terminator) and returns the bytes written; 0 when the runtime
// cannot demangle it or memory runs out. Allocates and frees one block.
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_NO_EXIT usize demangle_type_name(const char* mangled, char* output, usize capacity) noexcept;

} // namespace stxlib::host
