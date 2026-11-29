#pragma once

// What the POSIX I/O backends share (src/hosted/io_backend.hpp): the handle
// calls in io_posix.cpp, and the registration each poller module (epoll,
// kqueue, poll) defines for them.
//
// Records: the POSIX handle calls keep each listener's socket path at the
// start of LoopState::backend_records; the poller's own records follow, at
// poller_records.

#include "stxlib/detail/early_exit.hpp"
#include "stxlib/error.hpp"
#include "stxlib/result.hpp"
#include "stxlib/types.hpp"

namespace stxlib::io {

struct LoopState;

namespace posix {

// Bytes for one listener's path record: a length and the path (the size of
// sockaddr_un's sun_path everywhere we build: 104 on macOS and FreeBSD, 108
// on Linux, checked in io_posix.cpp).
inline constexpr usize listener_path_bytes = 112;

[[nodiscard]] usize listener_bytes(u32 listeners) noexcept;
[[nodiscard]] Byte* poller_records(LoopState& loop) noexcept;
[[nodiscard]] ForeignCode errno_code(int error) noexcept;
// Non-blocking and close-on-exec; false with errno set.
[[nodiscard]] bool set_flags(int descriptor) noexcept;

// ---- Defined by the poller module ----

// Registers descriptor for read and write readiness under token.
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN OperationStatus watch(LoopState& loop, u32 token, int descriptor) noexcept;
// Before the descriptor is closed (epoll: a duplicate elsewhere would keep
// the registration alive).
STXLIB_EARLY_EXIT_FOREIGN void unwatch(LoopState& loop, u32 token, int descriptor) noexcept;

} // namespace posix

} // namespace stxlib::io
