// The host C library's stream lock on stderr, taken from another thread:
// _lock_file and _unlock_file on Windows (declared by STXlib's stdio.h and
// defined by its C library, src/hosted/windows/libc), flockfile and
// funlockfile elsewhere. A holder thread locks stderr; a writer thread's
// fputs to stderr must wait until the holder unlocks, and must then finish;
// afterwards the main thread takes and releases the lock itself. Host C
// library only, no STXlib.
//
// A lock that is never released hangs rather than fails: ctest's TIMEOUT
// (CMakeLists.txt) ends it. The check that the writer waits is an absence
// check over a fixed interval: a slow writer can only make it pass, never
// fail.

#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <stdio.h>
#include <thread>

namespace {

void lock_stream(FILE* const stream) {
#if defined(_WIN32)
    ::_lock_file(stream);
#else
    ::flockfile(stream);
#endif
}

void unlock_stream(FILE* const stream) {
#if defined(_WIN32)
    ::_unlock_file(stream);
#else
    ::funlockfile(stream);
#endif
}

void wait_for(const std::atomic<bool>& flag) {
    while (!flag.load(std::memory_order_acquire)) std::this_thread::yield();
}

void another_thread_holds_stderr() {
    std::atomic<bool> held{false};
    std::atomic<bool> release{false};
    std::atomic<bool> writer_started{false};
    std::atomic<bool> written{false};

    std::thread holder([&held, &release] {
        lock_stream(stderr);
        held.store(true, std::memory_order_release);
        wait_for(release);
        unlock_stream(stderr);
    });
    wait_for(held);

    std::thread writer([&writer_started, &written] {
        writer_started.store(true, std::memory_order_release);
        const int result = std::fputs("stream lock: the writer ran after the holder unlocked\n", stderr);
        static_cast<void>(result);
        written.store(true, std::memory_order_release);
    });
    wait_for(writer_started);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const bool written_while_held = written.load(std::memory_order_acquire);
    CHECK(!written_while_held);

    release.store(true, std::memory_order_release);
    holder.join();
    writer.join();
    const bool written_after_release = written.load(std::memory_order_acquire);
    CHECK(written_after_release);

    lock_stream(stderr);
    const int result = std::fputs("stream lock: the main thread holds stderr\n", stderr);
    unlock_stream(stderr);
    CHECK(result >= 0);
}

} // namespace

int main() {
    another_thread_holds_stderr();
    const int status = stxlib_tests::finish("stream_lock_tests");
    return status;
}
