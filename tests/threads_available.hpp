#pragma once

// Whether this test program has threads, and the one way a test phase that
// needs them says it was skipped.
//
// Every target has threads except the web built with
// STXLIB_EMSCRIPTEN_THREADS OFF (CMakeLists.txt): there nothing is compiled
// or linked with -pthread, so the compiler does not define
// __EMSCRIPTEN_PTHREADS__, a std::thread cannot start (Emscripten's
// pthread_create stub answers ENOTSUP), Thread::start refuses, and
// Capability::threads is false. A phase that starts a thread reports
// "skipped: threads off: <phase>" there and does not fail; the program's
// single-threaded checks still run.
//
// The rule, one for every test: a test or phase that needs threads (a
// thread, a pool, a task group, a loop thread, a child, a stream's device
// thread) or a wait with a deadline (a call given a timeout, such as
// BlockingStream::write, waits on the host's futex inside the library) says
// so before it does, with
// skipped_without_threads or a branch on threads_available. Under
// STXLIB_EMSCRIPTEN_THREADS OFF, stxlib_thread_needs
// (tools/check_thread_needs.py) reads every registered program from main
// down and fails on a need reached without it; a site that needs nothing
// there (a refusal, a deadline already past) is registered on its line:
// `// thread-needs: none <reason>`.

#include <cstdio>

namespace stxlib_tests {

#if defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)
inline constexpr bool threads_available = false;
#else
inline constexpr bool threads_available = true;
#endif

// True, after the skip line, when `phase` needs threads this program does
// not have; the phase then returns at once.
inline bool skipped_without_threads(const char* const phase) {
    if constexpr (threads_available) {
        static_cast<void>(phase);
        return false;
    } else {
        std::printf("skipped: threads off: %s\n", phase);
        return true;
    }
}

} // namespace stxlib_tests
