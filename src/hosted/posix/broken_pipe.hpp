#pragma once

// A write to a closed peer is EPIPE, never a signal, in two ways:
// - a program's own STXlib ignores SIGPIPE for the process
//   (ignore_broken_pipes, stxlib/events.hpp), and BrokenPipeHold is empty;
// - a private state (STXLIB_STATE_PRIVATE: a guest module inside another
//   program) changes no signal disposition of its host. ignore_broken_pipes
//   then does nothing, and each write holds a BrokenPipeHold.
//
// The hold blocks SIGPIPE on this thread for the write, takes back the one
// the write raised (the host directs it at the writing thread) and restores
// the thread's mask. A SIGPIPE already pending is the host program's and
// stays pending. errno is left as the write set it.

#if defined(STXLIB_STATE_PRIVATE)
#include <cerrno>
#include <ctime>

#include <pthread.h>
#include <signal.h>
#endif

namespace stxlib::posix {

#if defined(STXLIB_STATE_PRIVATE)
class BrokenPipeHold final {
public:
    BrokenPipeHold() noexcept {
        static_cast<void>(sigemptyset(&pipe_));
        static_cast<void>(sigaddset(&pipe_, SIGPIPE));
        // Pending already: blocked here by the host, so the write is safe.
        if (pending()) return;
        held_ = ::pthread_sigmask(SIG_BLOCK, &pipe_, &previous_) == 0;
    }
    ~BrokenPipeHold() {
        if (!held_) return;
        const int error = errno;
        if (pending()) take();
        static_cast<void>(::pthread_sigmask(SIG_SETMASK, &previous_, nullptr));
        errno = error;
    }
    BrokenPipeHold(const BrokenPipeHold&) = delete;
    BrokenPipeHold& operator=(const BrokenPipeHold&) = delete;
    BrokenPipeHold(BrokenPipeHold&&) = delete;
    BrokenPipeHold& operator=(BrokenPipeHold&&) = delete;

private:
    [[nodiscard]] static bool pending() noexcept {
        sigset_t waiting{};
        static_cast<void>(sigemptyset(&waiting));
        const bool result = ::sigpending(&waiting) == 0 && sigismember(&waiting, SIGPIPE) == 1;
        return result;
    }
    void take() const noexcept {
#if defined(__APPLE__)
        // No sigtimedwait; the signal is pending, so this returns at once.
        int taken = 0;
        static_cast<void>(::sigwait(&pipe_, &taken));
#else
        const timespec at_once{};
        static_cast<void>(::sigtimedwait(&pipe_, nullptr, &at_once));
#endif
    }

    sigset_t pipe_{};
    sigset_t previous_{};
    bool held_{false};
};
#else
class BrokenPipeHold final {
public:
    // Not trivial, so that a hold is a used object in both forms.
    BrokenPipeHold() noexcept {}
    BrokenPipeHold(const BrokenPipeHold&) = delete;
    BrokenPipeHold& operator=(const BrokenPipeHold&) = delete;
    BrokenPipeHold(BrokenPipeHold&&) = delete;
    BrokenPipeHold& operator=(BrokenPipeHold&&) = delete;
};
#endif

} // namespace stxlib::posix
