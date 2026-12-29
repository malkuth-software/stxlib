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

#include "core/managed_runtime.hpp"
#include "core/managed_slot.hpp"
#include "hosted/atomic_wait_backend.hpp"
#include "state/state.hpp"
#include "stxlib/detail/cancellation.hpp"

#include <atomic>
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
    // The exit mark's key (arm_exit_mark), for its destructor passes.
    pthread_key_t exit_key;
};

static_assert(sizeof(Words) <= sizeof(managed::Slot::backend), "the web words fit the slot's backend words");

Words& words_of(managed::Slot& slot) noexcept {
    Words& result = *reinterpret_cast<Words*>(slot.backend);
    return result;
}

// The run's exit mark (managed_thread.hpp, await_end; Slot::thread_gone):
// a key whose destructor re-arms it (sets it to the slot again) on every
// destructor pass up to the last, and only then marks the thread gone
// (core: mark_gone), so the mark comes after every other key destructor of
// the thread that finishes in an earlier pass. POSIX gives no portable
// test for "no other key of the thread still holds a value", so the
// destructor does not stop sooner: it re-arms through every pass but the
// last. The pass count is one STXlib constant on every host: 4, POSIX's
// minimum for PTHREAD_DESTRUCTOR_ITERATIONS (_POSIX_THREAD_DESTRUCTOR_ITERATIONS
// is 4 by the standard) and the value glibc, musl, macOS and FreeBSD use. A
// host that runs more passes leaves more after the mark (the gap
// managed_thread.hpp admits, wider); one that ran fewer would leave its
// runs unmarked, so only their owners join them. In a glibc
// ThreadSanitizer build the mark comes one pass early: the sanitizer's own
// key, made before this one, ends the thread's sanitizer state in the last
// pass, and an instrumented destructor run after it faults
// (thread_exit_posix.cpp says the same of STXlib's own hook).
constexpr u32 exit_passes = 4;
#if defined(__has_feature)
#if __has_feature(thread_sanitizer) && defined(__GLIBC__)
#define STXLIB_MANAGED_EXIT_MARK_EARLY 1
#endif
#endif
#if defined(__SANITIZE_THREAD__) && defined(__GLIBC__) && !defined(STXLIB_MANAGED_EXIT_MARK_EARLY)
#define STXLIB_MANAGED_EXIT_MARK_EARLY 1
#endif
#if defined(STXLIB_MANAGED_EXIT_MARK_EARLY)
constexpr u32 mark_pass = exit_passes - 1;
#else
constexpr u32 mark_pass = exit_passes;
#endif

extern "C" void exit_pass(void* const value) {
    managed::Slot& slot = *static_cast<managed::Slot*>(value);
    const u32 pass = slot.exit_passes.fetch_add(1, std::memory_order_relaxed) + 1;
    if (pass < mark_pass && pthread_setspecific(words_of(slot).exit_key, value) == 0) return;
    managed::mark_gone(slot);
}

// On the run's thread at its start: the process's one key (stxlib_state's
// ProcessState, made at instantiation, so the same in every module),
// copied into the slot's words for the destructor passes. Armed, the mark
// is the key's; else (the host refused the set) the root's leave marks
// the thread.
void arm_exit_mark(managed::Slot& slot) noexcept {
    const state::ProcessState& process = state::current_process();
    if (process.managed_exit_key_made.load(std::memory_order_acquire) == 0) return;
    const pthread_key_t key = static_cast<pthread_key_t>(process.managed_exit_key.load(std::memory_order_relaxed));
    words_of(slot).exit_key = key;
    if (pthread_setspecific(key, &slot) == 0) slot.gone_at_exit = 1;
}

void* start_routine(void* const argument) {
    managed::Slot& slot = *static_cast<managed::Slot*>(argument);
    arm_exit_mark(slot);
    run_slot(slot);
    return nullptr;
}

} // namespace

void* reserve(const u64 bytes, const u64 alignment, ForeignCode& failure) noexcept {
#if !defined(__EMSCRIPTEN_PTHREADS__)
    // One thread (STXLIB_EMSCRIPTEN_THREADS OFF): no ManagedThread can run,
    // so their range is never taken. The instantiation refuses, and with it
    // every start; a fixed linear memory (ALLOW_MEMORY_GROWTH=0) keeps the
    // room for the program.
    static_cast<void>(bytes);
    static_cast<void>(alignment);
    failure = ForeignCode::of(ForeignFamily::posix_errno, ENOSYS);
    return nullptr;
#else
    void* const taken = ::sbrk(static_cast<intptr_t>(bytes + alignment));
    if (taken == reinterpret_cast<void*>(-1)) {
        failure = ForeignCode::of(ForeignFamily::posix_errno, errno);
        return nullptr;
    }
    const uptr start = reinterpret_cast<uptr>(taken);
    const uptr aligned = (start + static_cast<uptr>(alignment) - 1) & ~(static_cast<uptr>(alignment) - 1);
    return reinterpret_cast<void*>(aligned);
#endif
}

bool commit(void* const address, const u64 bytes) noexcept {
    static_cast<void>(address);
    static_cast<void>(bytes);
    return true;
}

void decommit(void* const address, const u64 bytes) noexcept { memset(address, 0, static_cast<size_t>(bytes)); }

u64 page_bytes() noexcept { return 65536; }

// The key once for the process: instantiation is serialised
// (managed_instantiating), and a key made by an earlier, refused
// instantiation is kept.
bool make_exit_mark(ForeignCode& failure) noexcept {
    state::ProcessState& process = state::current_process();
    if (process.managed_exit_key_made.load(std::memory_order_acquire) != 0) return true;
    pthread_key_t key{};
    const int made = pthread_key_create(&key, &exit_pass);
    if (made != 0) {
        failure = ForeignCode::of(ForeignFamily::posix_errno, made);
        return false;
    }
    process.managed_exit_key.store(static_cast<u64>(key), std::memory_order_relaxed);
    process.managed_exit_key_made.store(1, std::memory_order_release);
    return true;
}

bool install_handlers(ForeignCode& failure) noexcept {
    static_cast<void>(failure);
    return true;
}

bool start(managed::Slot& slot, const usize stack_bytes, ForeignCode& failure) noexcept {
    pthread_attr_t attributes;
    int error = pthread_attr_init(&attributes);
    if (error == 0) error = pthread_attr_setstacksize(&attributes, stack_bytes);
    // Joinable, the default: the join is the reap (reap, below).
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

// The join, the host's own report of the thread's end. A thread not yet
// marked gone (its exit mark: every key destructor but the last pass's is
// behind it) is not joined here, so the supervisor and a start never wait
// on content: the join waits only for the rest of the exit (the last
// pass's other key destructors, the C library's own teardown). The join is
// a cancellation point: cancellation stays off across it (the caller holds
// the slot's freeing hold). A join the host refuses (the thread no longer
// joinable) leaves nothing to wait for.
bool reap(managed::Slot& slot) noexcept {
    Words& words = words_of(slot);
    if (words.joined != 0) return true;
    if (__atomic_load_n(&slot.thread_gone, __ATOMIC_ACQUIRE) == 0) return false;
    {
        const detail::CancellationHold no_cancel;
        // stxc-wait: join stop then join: the thread's root is done and its exit mark set (thread_gone, read above), so only the rest of its exit is left
        static_cast<void>(pthread_join(words.thread, nullptr));
    }
    words.joined = 1;
    return true;
}

// Timed (an owner on a ManagedThread): one host wait on thread_gone (a
// wake, a signal or the interval ends it), so the owner meets its safe
// point after each, and reap joins once the mark is set. Untimed (an owner
// on any other thread): the join itself, mark or no mark, since the owner
// waits on its own run anyway.
bool await_gone(managed::Slot& slot, const bool timed, const Duration interval) noexcept {
    if (timed) {
        if (__atomic_load_n(&slot.thread_gone, __ATOMIC_ACQUIRE) == 0) {
            static_cast<void>(atomic_wait_backend::wait(&slot.thread_gone, 0U, true, interval));
        }
        const bool result = __atomic_load_n(&slot.thread_gone, __ATOMIC_ACQUIRE) != 0;
        return result;
    }
    Words& words = words_of(slot);
    if (words.joined == 0) {
        const detail::CancellationHold no_cancel;
        // stxc-wait: join stop then join: the owner's own run, whose root is done (await_end waited for its end first)
        static_cast<void>(pthread_join(words.thread, nullptr));
        words.joined = 1;
    }
    return true;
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
