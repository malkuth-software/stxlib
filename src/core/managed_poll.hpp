#pragma once

// The ManagedThread profile's runtime ABI: the words and the call that
// tools/managed_safepoints (the safe-point pass plugin) emits in content
// compiled with the profile (cmake/StxlibManagedProfile.cmake,
// stxlib_managed_profile). Declared here only; the ManagedThread runtime
// defines the record and the slow path (src/core/managed_thread.cpp). The
// pass names every symbol below by its spelling, so the record's layout and
// the names are fixed: a change is a new abi_version, and the pass and the
// runtime move together.
//
// The record, one per thread, holds three words, so a function computes
// the record's address once (at its entry) and every poll and bracket in it
// is one load or store at a fixed offset:
//
//   condemn        Non-zero once the calling thread's run is condemned.
//                  Zero for ever on a thread that is no run. The runtime
//                  stores it from any thread through the address the run
//                  registered at its start (relaxed: the next poll reads
//                  it again).
//   foreign_depth  The calls into code the profile did not instrument that
//                  the thread is inside now. The pass adds one before such
//                  a call and takes it back after the return. Only the
//                  thread writes it; the supervisor reads it (relaxed) to
//                  report a run stuck in foreign code.
//   foreign_locks  Host locks the thread took through a call the pass
//                  knows (pthread_mutex_lock, std::mutex::lock,
//                  EnterCriticalSection, os_unfair_lock_lock and their
//                  kin) and has not let go: one up after a lock that
//                  succeeded, one down after an unlock, never below zero.
//                  Only the thread writes it.
//
// The poll is a relaxed load of condemn and a branch, predicted not taken,
// to stxlib_managed_poll_slow. The slow path is a safe point only when
// condemn is set, foreign_depth and foreign_locks are zero and STXlib's
// critical depth is zero (managed_runtime.hpp): then it jumps to the run's
// root and does not return. Otherwise it returns, and the next poll asks
// again. A poll is never a heartbeat.
//
// The mark. Every function the pass instruments carries the IR attribute
// instrumented_attribute and is placed in the profile's code section, whose
// bounds each module's linker defines:
//   ELF     section stxlib_managed_text, bounded by
//           __start_stxlib_managed_text and __stop_stxlib_managed_text
//   Mach-O  section __TEXT,__stxmanaged, bounded by
//           section$start$__TEXT$__stxmanaged and
//           section$end$__TEXT$__stxmanaged
//   COFF    section .text$stxmanaged_m, between the markers
//           __stxlib_managed_begin (.text$stxmanaged_a) and
//           __stxlib_managed_end (.text$stxmanaged_z), one pair per image
// A call whose target lies outside the calling module's section is
// foreign, and is bracketed. A program counter inside the section is
// instrumented code of that module.

#include "stxlib/types.hpp"

#include <atomic>
#include <cstddef>

namespace stxlib::managed_poll {

// 2: COFF reaches the record through a per-module pointer (below); ELF and
// Mach-O are as in 1.
inline constexpr u32 abi_version = 2;

struct alignas(16) Words final {
    std::atomic<u32> condemn;
    std::atomic<u32> foreign_depth;
    std::atomic<u32> foreign_locks;
    u32 reserved;
};
static_assert(sizeof(std::atomic<u32>) == sizeof(u32), "the pass reads each word as an i32");
static_assert(offsetof(Words, condemn) == 0, "the pass reads condemn at offset 0");
static_assert(offsetof(Words, foreign_depth) == 4, "the pass writes foreign_depth at offset 4");
static_assert(offsetof(Words, foreign_locks) == 8, "the pass writes foreign_locks at offset 8");
static_assert(sizeof(Words) == 16, "the pass declares the record as 16 bytes");

// The IR attribute on every instrumented function, and the one the pass
// gives a declared cancellation boundary (STXLIB_MANAGED_BOUNDARY,
// stxlib/managed_thread.hpp).
inline constexpr const char* instrumented_attribute = "stxlib-managed";
inline constexpr const char* boundary_attribute = "stxlib-managed-boundary";

} // namespace stxlib::managed_poll

extern "C" {

#if defined(_WIN32)
// COFF: a DLL exports no thread_local, so no module can share one record
// symbol with stxlib_state. The record of a run is its slot's
// (Slot::words, in the ManagedThread registry stxlib_state owns, committed
// for the process's life); each module holds its own pointer to it, a
// trivially destructible thread_local, null until resolved. The emitted
// sequence, once at a function's entry:
//     %at = load ptr, ptr <thread-local address of stxlib_managed_poll_words_at>
//     %unset = icmp eq ptr %at, null          ; branch weights: unlikely
//     br %unset, cold: %got = call ptr @stxlib_managed_poll_resolve()
//     %words = phi [%at], [%got]
// and every poll and bracket then uses %words at the offsets above, as on
// ELF. stxlib_managed_poll_resolve asks stxlib_state once per thread per
// module and caches the answer in that module's pointer: the slot's record
// on a run, otherwise a record of the module's own for that thread (a
// sentinel nothing condemns). It never returns null. Both are defined in
// every module that links STXlib (core/managed_thread.cpp), with module
// (dso_local) linkage.
extern constinit thread_local stxlib::managed_poll::Words* stxlib_managed_poll_words_at;
[[gnu::cold]] stxlib::managed_poll::Words* stxlib_managed_poll_resolve() noexcept;
#else
// The calling thread's record. Constant-initialised to zero; defined once,
// in stxlib_state (state.cpp), and shared by every module.
extern constinit thread_local stxlib::managed_poll::Words stxlib_managed_poll_words;
#endif

// The poll's slow path: a safe point when the conditions above hold (then
// it does not return), a return otherwise.
[[gnu::cold]] void stxlib_managed_poll_slow() noexcept;

} // extern "C"
