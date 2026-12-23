// ManagedThread on the web (Emscripten with pthreads;
// hosted/managed_thread_backend.hpp).
//
// A run is a joinable pthread, which Emscripten runs in a Web Worker,
// joined by its reap (reap, below). Wasm has no
// signals and no thread suspension, and a Worker is never terminated
// (Worker.terminate() ends it at an arbitrary instruction, which the safe
// points ruling rules out: managed_slot.hpp): a condemned run reaches its
// root itself at its next safe point (an STXlib wait's slice, a blocking
// call's return, a heartbeat, a stop point), on its own thread, or is
// abandoned until it does. preempt sends nothing.
//
// The range is linear memory taken once with sbrk (as
// minmallocpp_os_emscripten.cpp reserves); linear memory has no
// decommit, so a slot's bytes stay the program's and decommit writes zeros
// (commit's "reading zero the first time" holds after a reuse). The build
// default sizes the range small for that reason (two slots of 32 MiB).
//
// What the web does not give: a crash (a wasm trap) ends the whole program,
// not a run, so the crash path is not taken; a run's CPU time is not
// readable (zero); and the stack sample is empty. Both are listed in
// managed_thread.hpp.

#include "hosted/managed_thread_backend.hpp"

#include "hosted/atomic_wait_backend.hpp"
#include "stxlib/detail/cancellation.hpp"

#include "core/managed_runtime.hpp"
#include "core/managed_slot.hpp"

#include <emscripten/threading.h>
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

namespace stxlib::managed_backend {

namespace {

struct Words final {
    pthread_t thread;
    // 1 once reap has joined the thread (only the slot's freeing hold's
    // holder reads or writes it; start clears it).
    u32 joined;
};

static_assert(sizeof(Words) <= sizeof(managed::Slot::backend), "the web words fit the slot's backend words");

Words& words_of(managed::Slot& slot) noexcept {
    Words& result = *reinterpret_cast<Words*>(slot.backend);
    return result;
}

void* start_routine(void* const argument) {
    managed::Slot& slot = *static_cast<managed::Slot*>(argument);
    run_slot(slot);
    return nullptr;
}

} // namespace

void* reserve(const u64 bytes, const u64 alignment, ForeignCode& failure) noexcept {
    void* const taken = ::sbrk(static_cast<intptr_t>(bytes + alignment));
    if (taken == reinterpret_cast<void*>(-1)) {
        failure = ForeignCode::of(ForeignFamily::posix_errno, errno);
        return nullptr;
    }
    const uptr start = reinterpret_cast<uptr>(taken);
    const uptr aligned = (start + static_cast<uptr>(alignment) - 1) & ~(static_cast<uptr>(alignment) - 1);
    return reinterpret_cast<void*>(aligned);
}

bool commit(void* const address, const u64 bytes) noexcept {
    static_cast<void>(address);
    static_cast<void>(bytes);
    return true;
}

void decommit(void* const address, const u64 bytes) noexcept { memset(address, 0, static_cast<size_t>(bytes)); }

u64 page_bytes() noexcept { return 65536; }

bool install_handlers(ForeignCode& failure) noexcept {
    static_cast<void>(failure);
    return true;
}

bool start(managed::Slot& slot, const usize stack_bytes, ForeignCode& failure) noexcept {
    pthread_attr_t attributes;
    int error = pthread_attr_init(&attributes);
    if (error == 0) error = pthread_attr_setstacksize(&attributes, stack_bytes);
    // Joinable: the join is the reap (reap, below).
    if (error == 0) error = pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_JOINABLE);
    pthread_t thread{};
    if (error == 0) error = pthread_create(&thread, &attributes, &start_routine, &slot);
    static_cast<void>(pthread_attr_destroy(&attributes));
    if (error != 0) {
        failure = ForeignCode::of(ForeignFamily::posix_errno, error);
        return false;
    }
    words_of(slot).thread = thread;
    words_of(slot).joined = 0;
    return true;
}

PreemptStep preempt(managed::Slot& slot) noexcept {
    static_cast<void>(slot);
    return PreemptStep::deferred;
}

Duration cpu_time(managed::Slot& slot) noexcept {
    static_cast<void>(slot);
    return Duration{};
}

// The join: once the thread's GoneRecord is released (thread_gone), the
// thread has only the rest of its exit left (the key destructors after
// STXlib's, the C library's own teardown), and pthread_join returns once
// the host has finished with it, its stack included. A slot whose thread is
// not yet marked gone is not joined, so the supervisor and a start wait only
// for that rest. The join is a cancellation point: cancellation stays off
// across it (the caller holds the slot's freeing hold). A join the host
// refuses (the thread no longer joinable) leaves nothing to wait for.
bool reap(managed::Slot& slot) noexcept {
    Words& words = words_of(slot);
    if (words.joined != 0) return true;
    if (__atomic_load_n(&slot.thread_gone, __ATOMIC_ACQUIRE) == 0) return false;
    {
        const detail::CancellationHold no_cancel;
        // stxc-wait: join stop then join: the thread's root is done and its GoneRecord released (thread_gone, read above), so only the rest of its exit is left
        static_cast<void>(pthread_join(words.thread, nullptr));
    }
    words.joined = 1;
    return true;
}

// core's mark_gone stores thread_gone and wakes the word (the GoneRecord's
// release in STXlib's thread-exit hook, or the root's leave when the thread
// has no record). Timed: one host wait (a wake, a signal or the interval
// ends it), so a ManagedThread waiting in slices meets its safe point after
// each; untimed: until the word is set.
bool await_gone(managed::Slot& slot, const bool timed, const Duration interval) noexcept {
    if (timed) {
        if (__atomic_load_n(&slot.thread_gone, __ATOMIC_ACQUIRE) == 0) {
            static_cast<void>(atomic_wait_backend::wait(&slot.thread_gone, 0U, true, interval));
        }
    } else {
        while (__atomic_load_n(&slot.thread_gone, __ATOMIC_ACQUIRE) == 0) {
            static_cast<void>(atomic_wait_backend::wait(&slot.thread_gone, 0U, false, Duration()));
        }
    }
    const bool result = __atomic_load_n(&slot.thread_gone, __ATOMIC_ACQUIRE) != 0;
    return result;
}

// A run reaching its root by itself (a condemn seen at a critical section's
// end): the cleanup runs on the run's thread, which then ends as a pthread.
void enter_root(managed::Slot& slot) noexcept {
    managed::root(slot);
    end_thread();
}

void end_thread() noexcept { pthread_exit(nullptr); }

void leaving(managed::Slot& slot) noexcept { static_cast<void>(slot); }

void close_ledger_entry(const u8 kind, const u64 value, const u64 extent) noexcept {
    static_cast<void>(extent);
    if (kind == static_cast<u8>(managed::LedgerKind::descriptor)) static_cast<void>(close(static_cast<int>(value)));
}

bool make_condemn_wake(managed::Slot& slot) noexcept {
    static_cast<void>(slot);
    return true;
}

void signal_condemn_wake(managed::Slot& slot) noexcept { static_cast<void>(slot); }

void release_condemn_wake(managed::Slot& slot) noexcept { static_cast<void>(slot); }

void sleep_for(const Duration interval) noexcept {
    const i64 total = interval.count_nanoseconds();
    timespec wanted{.tv_sec = static_cast<time_t>(total / 1000000000), .tv_nsec = static_cast<long>(total % 1000000000)};
    timespec left{};
    while (nanosleep(&wanted, &left) != 0 && errno == EINTR) wanted = left;
}

} // namespace stxlib::managed_backend
