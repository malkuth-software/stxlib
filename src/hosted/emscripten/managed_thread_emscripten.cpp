// ManagedThread on the web (Emscripten with pthreads;
// hosted/managed_thread_backend.hpp).
//
// A run is a pthread, which Emscripten runs in a Web Worker. Wasm has no
// signals and no thread suspension, so a run is preempted by ending its
// Worker: Worker.terminate() from the main browser thread
// (MAIN_THREAD_ASYNC_EM_ASM, since only the page that made a Worker may
// end it), after the supervisor's announcement and the depth check (core:
// send_preempt, the pair with critical_enter), so no Worker is ended inside
// STXlib's allocator or with a Mutex held. The page then confirms the end
// in the slot's backend words, and the supervisor runs the root's cleanup
// for the gone Worker (core: reclaim_from_supervisor).
//
// The range is linear memory taken once with sbrk (as
// minmallocpp_os_emscripten.cpp reserves); linear memory has no
// decommit, so a slot's bytes stay the program's and decommit writes zeros
// (commit's "reading zero the first time" holds after a reuse). The build
// default sizes the range small for that reason (two slots of 32 MiB).
//
// What the web does not give: a crash (a wasm trap) ends the whole program,
// not a run, so the crash path is not taken; a run's CPU time is not
// readable (zero); and the stack sample is empty. A terminated Worker's
// Emscripten thread record (struct pthread, its stack and TLS) is not
// returned to Emscripten: it is reached through Emscripten's internal
// PThread.pthreads table, an interface Emscripten does not promise
// (src/lib/libpthread.js). Both are listed in managed_thread.hpp.

#include "hosted/managed_thread_backend.hpp"

#include "core/managed_runtime.hpp"
#include "core/managed_slot.hpp"

#include <emscripten.h>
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
    // Set by the page once Worker.terminate() returned (Atomics.store).
    u32 terminated;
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
    if (error == 0) error = pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pthread_t thread{};
    if (error == 0) error = pthread_create(&thread, &attributes, &start_routine, &slot);
    static_cast<void>(pthread_attr_destroy(&attributes));
    if (error != 0) {
        failure = ForeignCode::of(ForeignFamily::posix_errno, error);
        return false;
    }
    words_of(slot).thread = thread;
    return true;
}

PreemptStep preempt(managed::Slot& slot) noexcept {
    static_cast<void>(slot);
    return PreemptStep::refused;
}

Duration cpu_time(managed::Slot& slot) noexcept {
    static_cast<void>(slot);
    return Duration{};
}

bool reap(managed::Slot& slot) noexcept {
    const bool result = slot.thread_gone.load(std::memory_order_acquire) != 0;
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

bool terminate_worker(managed::Slot& slot) noexcept {
    Words& words = words_of(slot);
    MAIN_THREAD_ASYNC_EM_ASM(
        {
            var entry = PThread.pthreads[$0];
            if (entry && entry.worker) {
                entry.worker.terminate();
            } else if (entry && entry.terminate) {
                entry.terminate();
            }
            delete PThread.pthreads[$0];
            Atomics.store(HEAPU32, $1 >> 2, 1);
        },
        words.thread, &words.terminated);
    return true;
}

bool terminated(managed::Slot& slot) noexcept {
    const bool result = __atomic_load_n(&words_of(slot).terminated, __ATOMIC_ACQUIRE) != 0;
    return result;
}

bool terminates_workers() noexcept { return true; }

} // namespace stxlib::managed_backend
