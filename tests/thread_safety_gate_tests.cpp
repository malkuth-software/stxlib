// The thread-safety gate's own check (STXC F1; include/stxlib/
// thread_safety.hpp). ctest compiles this file twice with the gate's flags
// (CMakeLists.txt, stxlib_thread_safety_gate and
// stxlib_thread_safety_gate_refuses): as it is, it must compile, which
// proves the lock types' marks admit the ordinary uses; with
// STXLIB_THREAD_SAFETY_MISUSE defined it must not, which proves the
// analysis is on and the marks reach it (a gate that passed with the
// analysis off would pass anything).

#include "stxlib/thread_safety.hpp"
#include "stxlib/threads.hpp"
#include "stxlib/types.hpp"

namespace {

class Counter final {
public:
    void add() noexcept {
        const stxlib::ScopedLock held(mutex_);
        count_ = count_ + 1;
    }
    [[nodiscard]] stxlib::u64 read() noexcept {
        stxlib::UniqueLock held(mutex_);
        const stxlib::u64 result = count_;
        held.unlock();
        return result;
    }
    // A deferred lock: named unlocked, then taken (the analysis follows it
    // from deferred, which excludes the mutex, through lock to the
    // destructor's release).
    void add_deferred() noexcept {
        stxlib::UniqueLock held = stxlib::UniqueLock::deferred(mutex_);
        held.lock();
        count_ = count_ + 1;
    }
    void add_twice() noexcept {
        const stxlib::ScopedLock held(mutex_);
        add_locked();
        add_locked();
    }
    [[nodiscard]] bool try_add() noexcept {
        if (!mutex_.try_lock()) return false;
        count_ = count_ + 1;
        mutex_.unlock();
        return true;
    }
#if defined(STXLIB_THREAD_SAFETY_MISUSE)
    // Each of these is refused by the analysis.
    void add_unlocked() noexcept { count_ = count_ + 1; }
    void call_without_lock() noexcept { add_locked(); }
    void lock_and_leave() noexcept { mutex_.lock(); }
#endif

private:
    void add_locked() noexcept STXLIB_REQUIRES(mutex_) { count_ = count_ + 1; }

    stxlib::Mutex mutex_{};
    stxlib::u64 count_ STXLIB_GUARDED_BY(mutex_){0};
};

class Reentrant final {
public:
    void add() noexcept {
        const stxlib::RecursiveLock held(mutex_);
        count_ = count_ + 1;
    }

private:
    stxlib::RecursiveMutex mutex_{};
    stxlib::u64 count_ STXLIB_GUARDED_BY(mutex_){0};
};

} // namespace

int stxlib_thread_safety_gate_uses() {
    Counter counter;
    counter.add();
    counter.add_twice();
    counter.add_deferred();
    static_cast<void>(counter.try_add());
    Reentrant reentrant;
    reentrant.add();
    const int result = static_cast<int>(counter.read());
    return result;
}
