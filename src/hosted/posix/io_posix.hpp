#pragma once

// What the POSIX I/O backends share (src/hosted/io_backend.hpp): the handle
// calls in io_posix.cpp, and the registration each poller module (epoll,
// kqueue, poll) defines for them.
//
// Records: the POSIX handle calls keep each listener's socket path at the
// start of LoopState::backend_records (listener_bytes of them); a poller's
// own records follow (io_poll.cpp's, at the next 64-byte boundary).

#include "stxlib/detail/early_exit.hpp"
#include "stxlib/error.hpp"
#include "stxlib/result.hpp"
#include "stxlib/types.hpp"

namespace stxlib::io {

struct LoopState;

namespace posix {

// Bytes for one listener's path record: a length and the path (the size of
// sockaddr_un's sun_path everywhere we build: 104 on macOS and FreeBSD, 108
// on Linux, 126 on Haiku, checked in io_posix.cpp).
inline constexpr usize listener_path_bytes = 128;

[[nodiscard]] usize listener_bytes(u32 listeners) noexcept;
[[nodiscard]] ForeignCode errno_code(int error) noexcept;
// Non-blocking and close-on-exec; false with errno set.
[[nodiscard]] bool set_flags(int descriptor) noexcept;
// A pipe whose ends are close-on-exec from creation where the host has
// pipe2 (not macOS, where set_flags marks them next); false with errno set.
[[nodiscard]] bool open_cloexec_pipe(int (&ends)[2]) noexcept;
// Closes a descriptor through the run's ledger (managed_runtime.hpp): not
// at all when a killed run's root closed it already.
void close_ledgered(int descriptor) noexcept;
// Records a descriptor the host just made (`made`; below zero when the host
// failed, errno set) in the run's ledger (managed_runtime.hpp): the
// descriptor, or -1 with errno set, EMFILE when the ledger was full (the
// descriptor then closed unrecorded). Called inside the CriticalScope that
// also holds the host's call, so a preempt never strands the descriptor.
[[nodiscard]] int ledger_descriptor(int made) noexcept;

// ---- Defined by the poller module ----

// Registers descriptor for read and write readiness under token.
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN OperationStatus watch(LoopState& loop, u32 token, int descriptor) noexcept;
// Before the descriptor is closed (epoll: a duplicate elsewhere would keep
// the registration alive).
STXLIB_EARLY_EXIT_FOREIGN void unwatch(LoopState& loop, u32 token, int descriptor) noexcept;

// ---- Process watches (Loop::watch_process) ----
//
// A process event's key in the poller (epoll's data.u64, kqueue's udata):
// the slot in bits 0..15, the generation in bits 16..47 and the kind above.
// A stream's token is a plain u32 below 2^16, so a key never reads as one.
inline constexpr u32 key_generation_shift = 16;
inline constexpr u32 key_kind_shift = 48;
inline constexpr u64 key_kind_process = 1;
inline constexpr u64 key_kind_child_pipe = 2;
[[nodiscard]] constexpr u64 process_key(const u32 slot, const u32 generation) noexcept {
    const u64 result = (key_kind_process << key_kind_shift) | (static_cast<u64>(generation) << key_generation_shift) |
                       static_cast<u64>(slot);
    return result;
}
[[nodiscard]] constexpr u64 key_kind(const u64 key) noexcept { return key >> key_kind_shift; }

// How a poller took a watch.
struct ProcessWatch final {
    enum class Kind : u8 {
        watched = 0,     // handle is a pidfd in the poller, or process_watch_kqueue
        use_signal = 1,  // no pidfd: the SIGCHLD fallback (epoll only)
        gone = 2,        // kqueue: no such process (it exited and was reaped, or never was ours)
        unsupported = 3, // the poll fallback without a pidfd
        failed = 4,      // error holds errno
    };
    Kind kind{Kind::unsupported};
    i64 handle{-1};
    int error{0};
};

// Defined by the poller module. Any thread.
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN ProcessWatch watch_process(LoopState& loop, u32 slot, u32 generation,
                                                                   i64 process) noexcept;
// Ends what the poller registered for a watch whose handle is not a pidfd
// (kqueue: deletes the knote). A pidfd is closed by io_posix.cpp.
STXLIB_EARLY_EXIT_FOREIGN void unwatch_process(LoopState& loop, i64 handle, i64 process) noexcept;
// epoll: puts the SIGCHLD pipe's read end in the poller (edge-triggered,
// key_kind_child_pipe), once per loop. Elsewhere false.
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN bool watch_child_pipe(LoopState& loop, int read_end) noexcept;

// Defined by io_posix.cpp, for the pollers' harvest (the waiter).
// A Linux pidfd for `process`; -1 with errno set (ENOSYS: no pidfd here).
[[nodiscard]] int open_pidfd(i64 process) noexcept;
// A watched process of `slot` at `generation` exited: ends the watch and
// marks the slot returned with job_exited, once; a stale key is counted.
void note_process_exit(LoopState& loop, u32 slot, u32 generation) noexcept;
// The same from a poller's key.
void note_process_key(LoopState& loop, u64 key) noexcept;
// The SIGCHLD fallback: looks (waitid with WNOWAIT, reaping nothing) at
// every watched process of the loop the fallback serves, and notes those
// that exited. Called on the child pipe's edge and on child_check.
void check_children(LoopState& loop) noexcept;

} // namespace posix

} // namespace stxlib::io
