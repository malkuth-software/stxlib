#pragma once

// The blocking edge's host calls (include/stxlib/io.hpp, BlockingEdge;
// docs/dev/io_layer.md, section 15): one synchronous call at a time on an
// inherited handle, which another thread can always end. Defined in
// posix/io_blocking_posix.cpp, windows/io_blocking_windows.cpp and
// emscripten/io_emscripten.cpp (unsupported).
//
// A Call is used by one thread (the edge's reader or writer) and cancelled
// by another (stop). cancel is sticky: every call after it returns
// cancelled at once, and the call in progress returns cancelled (or what
// it had done) as soon as the host lets it.

#include "stxlib/detail/early_exit.hpp"
#include "stxlib/error.hpp"
#include "stxlib/result.hpp"
#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

namespace stxlib::io::blocking {

struct Call final {
    i64 handle{-1};
    // POSIX: the wake pipe's ends (poll watches the read end).
    i64 wake_read{-1};
    i64 wake_write{-1};
    // Windows: the calling thread, duplicated, for CancelSynchronousIo.
    i64 thread{0};
    u32 in_call{0};
    u32 cancelled{0};
};

struct Step final {
    enum class Kind : u8 {
        bytes = 0,     // count bytes moved
        ended = 1,     // read: the writer closed; write: the reader closed
        cancelled = 2, // cancel ended the call
        failed = 3,    // the host's code
    };
    Kind kind{Kind::failed};
    usize count{0};
    ForeignCode code{};
};

// Readies call for handle (POSIX: the wake pipe). Failures: the host's.
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN OperationStatus open(Call& call, i64 handle) noexcept;
// On the thread that will make the calls, before the first (Windows: the
// thread handle cancel uses). Failures: the host's.
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN OperationStatus bind_thread(Call& call) noexcept;
// Blocks until some bytes, the end, a failure or cancel.
// stxc-wait: io-backend the edge's read; cancel ends it
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN Step read(Call& call, MutableView<Byte> into) noexcept;
// Blocks until some of bytes are written (at least one), the end, a
// failure or cancel. The caller repeats for the rest.
// stxc-wait: io-backend the edge's write; cancel ends it
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN Step write(Call& call, View<Byte> bytes) noexcept;
// Any thread; sticky. Returns once the call in progress (if any) has been
// told; never waits for the host beyond that.
STXLIB_EARLY_EXIT_FOREIGN void cancel(Call& call) noexcept;
// Closes the handle (the calling thread's, or after it is joined); cancel
// stays safe. Does nothing when closed already.
STXLIB_EARLY_EXIT_FOREIGN void close_handle(Call& call) noexcept;
// After the calling thread is joined and no cancel can come: releases what
// open and bind_thread made.
STXLIB_EARLY_EXIT_FOREIGN void close(Call& call) noexcept;

} // namespace stxlib::io::blocking
