// Tests of ManagedThread (include/stxlib/managed_thread.hpp). Each case is
// a class of content a ManagedThread must survive, not one defect: content
// that never yields (a spin), content that faults (a crash), content inside
// a host call that returns late (a blocking read, a condition wait),
// content that holds a lock when it is killed, content whose allocations
// and handles must all come back, and every run stuck at once while the
// supervisor keeps working. Tested, not proved: the handshakes they lean
// on are GenMC's (proofs/genmc/stxlib_managed_thread.c).
//
// A wasm trap ends the whole page, so the crash case is not run on the web;
// the web has no pipes, so the blocking-read case is not run there either.

#include "stxlib/managed_thread.hpp"
#include "stxlib/clocks.hpp"
#include "stxlib/io.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/pipes.hpp"
#include "stxlib/threads.hpp"

#include "test_support.hpp"

#include <atomic>

namespace {

using stxlib::Duration;
using stxlib::IntervalTime;
using stxlib::ManagedThread;
using stxlib::ManagedThreadBudget;
using stxlib::ManagedThreadDiagnostics;
using stxlib::ManagedThreadReason;
using stxlib::ManagedThreadState;
using stxlib::StopSignal;

constexpr Duration reclaim_limit = Duration::milliseconds(5000);

// Polls until the run is reclaimed or the limit passes; true when it was.
bool wait_reclaimed(const ManagedThread& thread) {
    const IntervalTime started = IntervalTime::now();
    while (!thread.reclaimed()) {
        if (reclaim_limit < IntervalTime::now().since(started)) return false;
        stxlib::sleep_for(Duration::milliseconds(5));
    }
    return true;
}

// Waits until the run says it reached its point (a flag it sets).
bool wait_flag(const std::atomic<int>& flag) {
    const IntervalTime started = IntervalTime::now();
    while (flag.load(std::memory_order_acquire) == 0) {
        if (reclaim_limit < IntervalTime::now().since(started)) return false;
        stxlib::sleep_for(Duration::milliseconds(1));
    }
    return true;
}

struct Spin final {
    std::atomic<int> reached{0};
    std::atomic<int> release{0};
};

void spin_forever(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Spin& spin = *static_cast<Spin*>(context);
    spin.reached.store(1, std::memory_order_release);
    volatile unsigned long long counter = 0;
    for (;;) counter = counter + 1;
}

// A spin is preempted: killed, condemned, with a program counter sampled.
void spin_is_killed() {
    Spin spin;
    ManagedThread thread;
    CHECK(thread.start(&spin_forever, &spin, ManagedThreadBudget{}).succeeded());
    CHECK(wait_flag(spin.reached));
    thread.condemn();
    CHECK(wait_reclaimed(thread));
    const ManagedThreadDiagnostics seen = thread.diagnostics();
    CHECK(seen.state == ManagedThreadState::killed);
    CHECK(seen.reason == ManagedThreadReason::condemned);
#if !defined(__EMSCRIPTEN__)
    CHECK(seen.preempt_pc != 0);
#endif
}

void returns(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    (*static_cast<Spin*>(context)).reached.store(1, std::memory_order_release);
}

// A run that returns ends, and its slot is used again by the next.
void return_is_ended_and_slots_reuse() {
    for (int round = 0; round < 32; ++round) {
        Spin spin;
        ManagedThread thread;
        CHECK(thread.start(&returns, &spin, ManagedThreadBudget{}).succeeded());
        CHECK(wait_reclaimed(thread));
        CHECK(thread.state() == ManagedThreadState::ended);
        CHECK(thread.diagnostics().reason == ManagedThreadReason::returned);
    }
}

// Every run stuck at once: the supervisor still condemns each by its
// deadline and reclaims it (it never waits on content).
void supervisor_outlives_stuck_runs() {
    const stxlib::u32 count = stxlib::default_managed_thread_configuration().slot_count;
    Spin spins[stxlib::maximum_managed_thread_slots];
    ManagedThread threads[stxlib::maximum_managed_thread_slots];
    ManagedThreadBudget budget{};
    budget.deadline = Duration::milliseconds(100);
    for (stxlib::u32 index = 0; index < count; ++index) {
        CHECK(threads[index].start(&spin_forever, &spins[index], budget).succeeded());
    }
    for (stxlib::u32 index = 0; index < count; ++index) {
        CHECK(wait_reclaimed(threads[index]));
        CHECK(threads[index].state() == ManagedThreadState::killed);
        CHECK(threads[index].diagnostics().reason == ManagedThreadReason::deadline);
    }
}

void beats_then_stops(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Spin& spin = *static_cast<Spin*>(context);
    for (int beat = 0; beat < 20; ++beat) {
        ManagedThread::heartbeat();
        stxlib::sleep_for(Duration::milliseconds(5));
    }
    spin.reached.store(1, std::memory_order_release);
    volatile unsigned long long counter = 0;
    for (;;) counter = counter + 1;
}

// A missed heartbeat condemns; the beats before it kept the run alive.
void missed_heartbeat_is_killed() {
    Spin spin;
    ManagedThread thread;
    ManagedThreadBudget budget{};
    budget.heartbeat = Duration::milliseconds(50);
    CHECK(thread.start(&beats_then_stops, &spin, budget).succeeded());
    CHECK(wait_reclaimed(thread));
    CHECK(spin.reached.load() == 1);
    CHECK(thread.state() == ManagedThreadState::killed);
    CHECK(thread.diagnostics().reason == ManagedThreadReason::heartbeat_missed);
}

#if !defined(__EMSCRIPTEN__)
void faults(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    static_cast<void>(context);
    volatile int* volatile target = nullptr;
    *target = 1;
}

// A fault in the content is the run's crash, not the process's.
void crash_is_crashed() {
    for (int round = 0; round < 4; ++round) {
        ManagedThread thread;
        CHECK(thread.start(&faults, nullptr, ManagedThreadBudget{}).succeeded());
        CHECK(wait_reclaimed(thread));
        const ManagedThreadDiagnostics seen = thread.diagnostics();
        CHECK(seen.state == ManagedThreadState::crashed);
        CHECK(seen.reason == ManagedThreadReason::crash);
        CHECK(seen.crash_code != 0);
    }
}

struct Blocked final {
    std::atomic<int> reached{0};
};

void reads_forever(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Blocked& blocked = *static_cast<Blocked*>(context);
    stxlib::OperationResult<stxlib::PipePair> made = stxlib::create_pipe();
    if (made.failed()) return;
    stxlib::PipePair pair = static_cast<stxlib::OperationResult<stxlib::PipePair>&&>(made).take_value();
    stxlib::Byte into[16];
    blocked.reached.store(1, std::memory_order_release);
    // The writer is the run's own and never writes: the read returns only
    // when the run is taken.
    static_cast<void>(pair.reader.read(stxlib::MutableView<stxlib::Byte>(into)));
}

// A run inside a host call that returns only late (a blocking read) is
// taken when the call returns, and the pipe's ends it opened are closed.
void late_return_is_killed() {
    Blocked blocked;
    ManagedThread thread;
    CHECK(thread.start(&reads_forever, &blocked, ManagedThreadBudget{}).succeeded());
    CHECK(wait_flag(blocked.reached));
    stxlib::sleep_for(Duration::milliseconds(20));
    thread.condemn();
    CHECK(wait_reclaimed(thread));
    const ManagedThreadDiagnostics seen = thread.diagnostics();
    CHECK(seen.state == ManagedThreadState::killed);
    CHECK(seen.handles_closed_at_kill >= 2);
}
#endif

#if !defined(__EMSCRIPTEN__)
struct Opening final {
    std::atomic<int> reached{0};
    std::atomic<int> keep_open{0};
};

// An I/O loop with a connected pair and a pipe: closed again by their own
// owners, or, with keep_open, left open for the kill.
void opens_handles(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Opening& opening = *static_cast<Opening*>(context);
    stxlib::OperationResult<stxlib::io::Loop> made = stxlib::io::Loop::create(stxlib::io::LoopLimits{});
    if (made.failed()) return;
    stxlib::io::Loop loop = static_cast<stxlib::OperationResult<stxlib::io::Loop>&&>(made).take_value();
    const stxlib::io::StreamOptions options{};
    const stxlib::io::StreamEvents events{};
    static_cast<void>(loop.open_pair(options, events, options, events));
    stxlib::OperationResult<stxlib::PipePair> piped = stxlib::create_pipe();
    if (piped.failed()) return;
    stxlib::PipePair pair = static_cast<stxlib::OperationResult<stxlib::PipePair>&&>(piped).take_value();
    if (opening.keep_open.load(std::memory_order_acquire) == 0) {
        stxlib::PipePair closed = static_cast<stxlib::PipePair&&>(pair);
        static_cast<void>(closed);
    }
    if (opening.keep_open.load(std::memory_order_acquire) == 0) {
        stxlib::io::Loop ended = static_cast<stxlib::io::Loop&&>(loop);
        static_cast<void>(ended);
    }
    opening.reached.store(1, std::memory_order_release);
    volatile unsigned long long counter = 0;
    for (;;) counter = counter + 1;
}

// Every handle a run's I/O opens is in its ledger, and every close of one
// passes the ledger: closed by their owners, none is held; left open, the
// kill closes them all.
void every_handle_passes_the_ledger() {
    {
        Opening opening;
        ManagedThread thread;
        CHECK(thread.start(&opens_handles, &opening, ManagedThreadBudget{}).succeeded());
        CHECK(wait_flag(opening.reached));
        const ManagedThreadDiagnostics seen = thread.diagnostics();
        CHECK(seen.handles_held == 0);
        CHECK(seen.handles_untracked == 0);
        thread.condemn();
        CHECK(wait_reclaimed(thread));
        CHECK(thread.diagnostics().handles_closed_at_kill == 0);
    }
    Opening opening;
    opening.keep_open.store(1, std::memory_order_release);
    ManagedThread thread;
    CHECK(thread.start(&opens_handles, &opening, ManagedThreadBudget{}).succeeded());
    CHECK(wait_flag(opening.reached));
    // The loop's poller, the pair's two ends and the pipe's two.
    CHECK(thread.diagnostics().handles_held >= 5);
    thread.condemn();
    CHECK(wait_reclaimed(thread));
    CHECK(thread.diagnostics().handles_closed_at_kill >= 5);
}
#endif

struct Waiting final {
    stxlib::Mutex mutex;
    stxlib::ConditionVariable condition;
    std::atomic<int> reached{0};
};

bool never(const void* const context) noexcept {
    static_cast<void>(context);
    return false;
}

void waits_forever(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Waiting& waiting = *static_cast<Waiting*>(context);
    stxlib::UniqueLock lock(waiting.mutex);
    waiting.reached.store(1, std::memory_order_release);
    waiting.condition.wait(lock, &never, nullptr);
}

// A run waiting on a condition nobody signals is taken, and lets go of the
// wait's Mutex: the next holder takes it whole.
void condition_wait_is_killed() {
    Waiting waiting;
    ManagedThread thread;
    CHECK(thread.start(&waits_forever, &waiting, ManagedThreadBudget{}).succeeded());
    CHECK(wait_flag(waiting.reached));
    thread.condemn();
    CHECK(wait_reclaimed(thread));
    CHECK(thread.state() == ManagedThreadState::killed);
    CHECK(waiting.mutex.try_lock());
    waiting.mutex.unlock();
}

struct Held final {
    stxlib::RobustMutex robust;
    stxlib::Mutex plain;
    std::atomic<int> reached{0};
    std::atomic<int> release{0};
};

void holds_robust(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Held& held = *static_cast<Held*>(context);
    stxlib::RobustLock lock = held.robust.lock();
    held.reached.store(1, std::memory_order_release);
    volatile unsigned long long counter = 0;
    for (;;) counter = counter + 1;
}

// A RobustMutex held at the kill is broken, not lost: the next lock takes
// it and reports torn until marked consistent.
void robust_lock_is_torn() {
    Held held;
    ManagedThread thread;
    CHECK(thread.start(&holds_robust, &held, ManagedThreadBudget{}).succeeded());
    CHECK(wait_flag(held.reached));
    thread.condemn();
    CHECK(wait_reclaimed(thread));
    CHECK(thread.diagnostics().locks_broken >= 1);
    CHECK(held.robust.broken());
    {
        stxlib::RobustLock lock = held.robust.lock();
        CHECK(lock.torn());
    }
    {
        stxlib::RobustLock lock = held.robust.lock();
        CHECK(lock.torn());
        lock.mark_consistent();
    }
    stxlib::RobustLock lock = held.robust.lock();
    CHECK(!lock.torn());
}

void holds_plain(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Held& held = *static_cast<Held*>(context);
    {
        stxlib::ScopedLock lock(held.plain);
        held.reached.store(1, std::memory_order_release);
        while (held.release.load(std::memory_order_acquire) == 0) {
        }
    }
    volatile unsigned long long counter = 0;
    for (;;) counter = counter + 1;
}

// A preempt never cuts a held Mutex: the run stays condemned while it
// holds one, and is taken at its unlock, which leaves the Mutex whole.
void plain_lock_defers_the_kill() {
    Held held;
    ManagedThread thread;
    CHECK(thread.start(&holds_plain, &held, ManagedThreadBudget{}).succeeded());
    CHECK(wait_flag(held.reached));
    thread.condemn();
    stxlib::sleep_for(Duration::milliseconds(50));
    CHECK(!thread.reclaimed());
    held.release.store(1, std::memory_order_release);
    CHECK(wait_reclaimed(thread));
    CHECK(thread.state() == ManagedThreadState::killed);
    CHECK(held.plain.try_lock());
    held.plain.unlock();
}

#if !defined(__EMSCRIPTEN__)
struct Crashing final {
    stxlib::Mutex plain;
    std::atomic<int> hook_torn{0};
};

void faults_holding_plain(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Crashing& crashing = *static_cast<Crashing*>(context);
    stxlib::ScopedLock lock(crashing.plain);
    volatile int* volatile target = nullptr;
    *target = 1;
}

// The owner's hook takes the lock the run left: it is let go first, so the
// hook finds it torn instead of waiting on itself.
void takes_left_lock(void* const context, const ManagedThreadState state) noexcept {
    static_cast<void>(state);
    Crashing& crashing = *static_cast<Crashing*>(context);
    const stxlib::ScopedLock lock(crashing.plain);
    crashing.hook_torn.store(lock.torn() ? 1 : 2, std::memory_order_release);
}

// Any lock a crashed holder left, whoever takes it next (the run's own
// hook, then every other taker): taken, never a fail-fast, and torn for
// each until one marks the state consistent.
void plain_lock_left_by_a_crash_is_torn() {
    Crashing crashing;
    ManagedThread thread;
    thread.set_reclaimed(&takes_left_lock);
    CHECK(thread.start(&faults_holding_plain, &crashing, ManagedThreadBudget{}).succeeded());
    CHECK(wait_reclaimed(thread));
    CHECK(thread.state() == ManagedThreadState::crashed);
    CHECK(thread.diagnostics().locks_broken >= 1);
    CHECK(crashing.hook_torn.load(std::memory_order_acquire) == 1);
    {
        const stxlib::ScopedLock lock(crashing.plain);
        CHECK(lock.torn());
    }
    CHECK(crashing.plain.try_lock());
    crashing.plain.unlock();
    {
        stxlib::ScopedLock lock(crashing.plain);
        CHECK(lock.torn());
        lock.mark_consistent();
        CHECK(!lock.torn());
    }
    const stxlib::ScopedLock lock(crashing.plain, stxlib::fail_if_torn);
    CHECK(!lock.torn());
}
#endif

struct Allocating final {
    std::atomic<int> reached{0};
    void* escaped{nullptr};
};

void allocates(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Allocating& allocating = *static_cast<Allocating*>(context);
    for (stxlib::usize index = 0; index < 4096; ++index) {
        const stxlib::usize bytes = 16 + (index * 37) % 4000 + (index % 64 == 0 ? 300000 : 0);
        void* const block = stxlib::memory::allocate(bytes, 16);
        if (block == nullptr) break;
        if (index % 3 == 0) stxlib::memory::release(block);
        if (index == 7) allocating.escaped = block;
    }
    allocating.reached.store(1, std::memory_order_release);
    volatile unsigned long long counter = 0;
    for (;;) counter = counter + 1;
}

// Everything a run allocated goes at its kill: the arena's use and its
// committed pages come back to zero, and a block that escaped to another
// thread is dropped when released late, not handed out twice.
void allocations_reclaim_to_zero() {
    Allocating allocating;
    ManagedThread thread;
    CHECK(thread.start(&allocates, &allocating, ManagedThreadBudget{}).succeeded());
    CHECK(wait_flag(allocating.reached));
    CHECK(thread.diagnostics().arena_bytes_in_use > 0);
    thread.condemn();
    CHECK(wait_reclaimed(thread));
    const ManagedThreadDiagnostics seen = thread.diagnostics();
    CHECK(seen.arena_bytes_in_use == 0);
    CHECK(seen.arena_bytes_committed == 0);
    CHECK(seen.arena_bytes_peak > 0);
    if (allocating.escaped != nullptr) {
        stxlib::memory::release(allocating.escaped);
        CHECK(thread.diagnostics().late_releases_dropped >= 1);
    }
}

struct HandedOut final {
    unsigned char* block{nullptr};
};

void hands_out(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    HandedOut& handed = *static_cast<HandedOut*>(context);
    unsigned char* const block = static_cast<unsigned char*>(stxlib::memory::allocate(4096, 16));
    if (block == nullptr) return;
    for (stxlib::usize index = 0; index < 4096; ++index) block[index] = static_cast<unsigned char>(index);
    handed.block = block;
}

// The class: a block a run hands out and returns with stays valid after
// the run ended, whichever thread releases it, and the arena goes only
// when the last such block comes back.
void returned_blocks_outlive_the_run() {
    HandedOut handed;
    ManagedThread thread;
    CHECK(thread.start(&hands_out, &handed, ManagedThreadBudget{}).succeeded());
    CHECK(wait_reclaimed(thread));
    CHECK(thread.state() == ManagedThreadState::ended);
    CHECK(handed.block != nullptr);
    if (handed.block == nullptr) return;
    bool intact = true;
    for (stxlib::usize index = 0; index < 4096; ++index) {
        if (handed.block[index] != static_cast<unsigned char>(index)) intact = false;
    }
    CHECK(intact);
    CHECK(thread.diagnostics().arena_bytes_in_use > 0);
    stxlib::memory::release(handed.block);
    const IntervalTime started = IntervalTime::now();
    while (thread.diagnostics().arena_bytes_committed != 0 && !(reclaim_limit < IntervalTime::now().since(started))) {
        stxlib::sleep_for(Duration::milliseconds(1));
    }
    const ManagedThreadDiagnostics seen = thread.diagnostics();
    CHECK(seen.arena_bytes_in_use == 0);
    CHECK(seen.arena_bytes_committed == 0);
    CHECK(seen.late_releases_dropped == 0);
}

void busy_once(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    static_cast<void>(context);
    const stxlib::ManagedCallBudget call(Duration::milliseconds(1), "busy_once");
    stxlib::sleep_for(Duration::milliseconds(20));
}

// A call over its budget is a diagnostic, not a kill.
void call_overrun_is_reported() {
    ManagedThread thread;
    CHECK(thread.start(&busy_once, nullptr, ManagedThreadBudget{}).succeeded());
    CHECK(wait_reclaimed(thread));
    const ManagedThreadDiagnostics seen = thread.diagnostics();
    CHECK(seen.state == ManagedThreadState::ended);
    CHECK(seen.overrun_count == 1);
    CHECK(Duration::milliseconds(1) < seen.overruns[0].took);
}

} // namespace

int main() {
    CHECK(stxlib::instantiate_managed_threads(stxlib::default_managed_thread_configuration()).succeeded());
    CHECK(!ManagedThread::on_managed_thread());
    spin_is_killed();
    return_is_ended_and_slots_reuse();
    supervisor_outlives_stuck_runs();
    missed_heartbeat_is_killed();
#if !defined(__EMSCRIPTEN__)
    crash_is_crashed();
    late_return_is_killed();
    plain_lock_left_by_a_crash_is_torn();
    every_handle_passes_the_ledger();
#endif
    condition_wait_is_killed();
    robust_lock_is_torn();
    plain_lock_defers_the_kill();
    allocations_reclaim_to_zero();
    returned_blocks_outlive_the_run();
    call_overrun_is_reported();
    return stxlib_tests::finish("managed_thread");
}
