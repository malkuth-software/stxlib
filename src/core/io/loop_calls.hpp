#pragma once

// Calls on a loop's state, for the library's own parts that keep the state
// rather than a Loop handle (BlockingEdge). A Loop is a handle, and it
// moves: LoopThread::stop moves it into the returned Stopping while the
// loop's thread still runs and still delivers events. The state does not
// move. It lives until the loop is destroyed, which comes after the last
// event the loop delivers (Stopping::join destroys it after the thread's
// run has returned). A part whose events the loop delivers keeps the
// state, so no event can reach a moved-from handle. Loop's own any-thread
// calls forward here.

#include "stxlib/io.hpp"

namespace stxlib::io {

struct LoopCalls final {
    // The state of a live loop. Requirement: loop.is_open().
    [[nodiscard]] static LoopState& state_of(Loop& loop) noexcept;
    // As Loop::claim, close, retire and resume.
    [[nodiscard]] static LaneClaim claim(LoopState& state, StreamId stream, usize bytes) noexcept;
    static CloseResult close(LoopState& state, StreamId stream, CloseMode mode) noexcept;
    static void retire(LoopState& state, const Grant& grant) noexcept;
    static void resume(LoopState& state, StreamId stream) noexcept;
};

} // namespace stxlib::io
