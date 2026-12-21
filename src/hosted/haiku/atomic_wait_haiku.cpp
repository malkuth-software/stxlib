// The atomic-wait module for Haiku (hosted/atomic_wait_backend.hpp).
//
// Haiku's public interface has no futex: libroot's own locks sleep through
// _kern_mutex_lock and _kern_mutex_unblock, which are private system calls
// (headers/private/system/syscalls.h) with no stability promise. This module
// therefore parks waiters on a fixed table of buckets, each a POSIX mutex
// and condition variable, chosen by the word's address:
//   - wait takes the word's bucket, reads the word under the bucket's mutex,
//     and sleeps on the bucket's condition only while it still holds the
//     expected value. A waker stores the word before it calls wake, and
//     wake takes the same mutex, so a waiter either reads the new value or
//     is already asleep when the broadcast comes: no wake is lost.
//   - Several words share a bucket, so wake_one broadcasts too: a single
//     signal could wake a waiter on another word and leave this word's
//     waiter asleep. The atomic-word contract allows a spurious return
//     (callers read the word again).
//   - A timed wait sleeps against CLOCK_MONOTONIC with
//     pthread_cond_clockwait (Haiku's posix/pthread.h), so the system clock
//     moving does not stretch it.

#include "hosted/atomic_wait_backend.hpp"

#include "state/state.hpp"
#include "stxlib/fail_fast.hpp"

#include <cerrno>
#include <cstdint>
#include <ctime>

#include <pthread.h>

namespace stxlib::atomic_wait_backend {

namespace {

constexpr i64 nanoseconds_per_second = 1000000000;
// The buckets are the process's (state::ProcessState::wait_buckets), so
// every module that links STXlib parks a word's waiters in one place.
using Bucket = state::ProcessState::WaitBucket;
constexpr usize bucket_count = state::ProcessState::wait_bucket_count;

[[noreturn]] void defect(const TextView message, const int error) noexcept {
    const ErrorRecord record =
        ErrorRecord::make(ErrorKind::internal_failure, "stxlib.atomic_word",
                          ErrorDetail{.foreign = ForeignCode::of(ForeignFamily::posix_errno, static_cast<i64>(error)),
                                      .message = message});
    fail_fast(record);
}

Bucket& bucket_of(const u32* const word) noexcept {
    // Words are at least four bytes apart; the low bits say nothing.
    const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(word);
    Bucket& result = state::current_process().wait_buckets[(address >> 4) % bucket_count];
    return result;
}

u32 read_word(const u32* const word) noexcept {
    const u32 result = __atomic_load_n(word, __ATOMIC_SEQ_CST);
    return result;
}

void lock(Bucket& bucket) noexcept {
    const int error = ::pthread_mutex_lock(&bucket.lock);
    if (error != 0) defect("pthread_mutex_lock failed", error);
}

void unlock(Bucket& bucket) noexcept {
    const int error = ::pthread_mutex_unlock(&bucket.lock);
    if (error != 0) defect("pthread_mutex_unlock failed", error);
}

void wake(const u32* const word) noexcept {
    Bucket& bucket = bucket_of(word);
    lock(bucket);
    const int error = ::pthread_cond_broadcast(&bucket.changed);
    unlock(bucket);
    if (error != 0) defect("pthread_cond_broadcast failed", error);
}

} // namespace

bool wait(const u32* const word, const u32 expected, const bool timed, const Duration interval) noexcept {
    Bucket& bucket = bucket_of(word);
    timespec deadline{};
    if (timed) {
        if (::clock_gettime(CLOCK_MONOTONIC, &deadline) != 0) defect("clock_gettime failed", errno);
        const i64 nanoseconds = interval.negative() ? 0 : interval.count_nanoseconds();
        i64 seconds = static_cast<i64>(deadline.tv_sec) + nanoseconds / nanoseconds_per_second;
        i64 fraction = static_cast<i64>(deadline.tv_nsec) + nanoseconds % nanoseconds_per_second;
        if (fraction >= nanoseconds_per_second) {
            fraction -= nanoseconds_per_second;
            seconds += 1;
        }
        deadline.tv_sec = static_cast<time_t>(seconds);
        deadline.tv_nsec = static_cast<long>(fraction);
    }
    lock(bucket);
    bool expired = false;
    if (read_word(word) == expected) {
        int error = 0;
        if (timed) {
            error = ::pthread_cond_clockwait(&bucket.changed, &bucket.lock, CLOCK_MONOTONIC, &deadline);
        } else {
            // stxc-wait: runtime the atomic-word wait itself, the mechanism under Mutex and ConditionVariable; ended by wake on the word
            error = ::pthread_cond_wait(&bucket.changed, &bucket.lock);
        }
        if (error == ETIMEDOUT) {
            expired = true;
        } else if (error != 0 && error != EINTR) {
            unlock(bucket);
            defect("pthread_cond_wait failed", error);
        }
    }
    unlock(bucket);
    return expired;
}

void wake_one(const u32* const word) noexcept { wake(word); }

void wake_all(const u32* const word) noexcept { wake(word); }

} // namespace stxlib::atomic_wait_backend
