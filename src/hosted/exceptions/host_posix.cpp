// The exception runtime's host on macOS and Linux (runtime.hpp). The
// thread's record is in stxlib_state's anchor (src/state/state.hpp,
// ThreadFlags), which needs no allocation and has one copy however many of
// the program's images use STXlib; storage is STXlib's allocator.

#include "hosted/exceptions/runtime.hpp"

#if defined(STXLIB_OWN_EXCEPTIONS) && !defined(_MSC_VER)

#include "state/state.hpp"

#include <cstdlib>
#include <unistd.h>

namespace stxlib::exceptions {

ThreadExceptions thread_exceptions() noexcept {
    const state::ThreadFlags& flags = state::current_flags();
    const ThreadExceptions result{static_cast<Flight*>(flags.exception_handled), static_cast<Flight*>(flags.exception_landing),
                                  flags.exceptions_uncaught, flags.exception_stopping};
    return result;
}

void set_thread_exceptions(const ThreadExceptions& thread) noexcept {
    state::ThreadFlags& flags = state::current_flags();
    flags.exception_handled = thread.handled;
    flags.exception_landing = thread.landing;
    flags.exceptions_uncaught = thread.uncaught;
    flags.exception_stopping = thread.stopping;
}

void* allocate_storage(const usize bytes) noexcept {
    void* const result = state::current_allocator().allocate(bytes, 16);
    return result;
}

void release_storage(void* const block) noexcept {
    static_cast<void>(state::current_allocator().release(block));
}

void write_error(const char* const text, const usize count) noexcept {
    usize done = 0;
    while (done < count) {
        // Only a time limit or a change to the descriptor could bound this write;
        // approved for new code on 2026-12-23, as the coordinator recorded.
        // stxc-wait: host-unbounded the last report of a program that is stopping; no io layer is safe to use there
        const ssize_t written = ::write(STDERR_FILENO, text + done, count - done);
        if (written <= 0) return; // no place to say so
        done += static_cast<usize>(written);
    }
}

void end_process() noexcept {
    // std-rules: allow(bare-termination) this is std::terminate's end, below stxlib::fail_fast
    std::abort();
}

} // namespace stxlib::exceptions

#endif
