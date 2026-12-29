// Tests of ManagedThread (include/stxlib/managed_thread.hpp). Each case is
// a class of content a ManagedThread must survive, not one defect, under
// the safe points rule (a run is taken only at a safe point): content that
// never reaches one (a spin: abandoned, then reclaimed when it returns),
// content parked in an STXlib wait or system call (a sleep, a blocking
// read, a condition wait: killed there), content at its heartbeat or stop
// point (killed there), content that faults (abandoned, its locks broken),
// content that holds a lock when it is condemned, content whose
// allocations and handles must all come back, and every run condemned at
// once while the supervisor keeps working. Tested, not proved: the
// handshakes they lean on are GenMC's (proofs/genmc/stxlib_managed_thread.c).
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
#include "threads_available.hpp"

#include <atomic>
#include <cstdio>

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

// Polls until the owner may let the run go (reclaimed or abandoned).
bool wait_let_go(const ManagedThread& thread) {
    const IntervalTime started = IntervalTime::now();
    while (!thread.let_go()) {
        if (reclaim_limit < IntervalTime::now().since(started)) return false;
        stxlib::sleep_for(Duration::milliseconds(1));
    }
    return true;
}

// Content parked at a safe point for ever: an STXlib sleep.
void park_at_safe_point() noexcept {
    for (;;) stxlib::sleep_for(Duration::milliseconds(1000));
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

// Spins, outside every safe point, until released; then returns.
void spin_until_released(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Spin& spin = *static_cast<Spin*>(context);
    spin.reached.store(1, std::memory_order_release);
    volatile unsigned long long counter = 0;
    while (spin.release.load(std::memory_order_acquire) == 0) counter = counter + 1;
}

// A spin is never cut: it is abandoned at once (let go, with a program
// counter sampled), and reclaimed by its own root when it returns.
void spin_is_abandoned_then_reclaimed() {
    Spin spin;
    ManagedThread thread;
    CHECK(thread.start(&spin_until_released, &spin, ManagedThreadBudget{}).succeeded());
    CHECK(wait_flag(spin.reached));
    thread.condemn();
    CHECK(wait_let_go(thread));
    CHECK(thread.state() == ManagedThreadState::abandoned_unsafe);
    CHECK(!thread.reclaimed());
#if !defined(__EMSCRIPTEN__)
    const IntervalTime started = IntervalTime::now();
    while (thread.diagnostics().preempt_pc == 0 && !(reclaim_limit < IntervalTime::now().since(started))) {
        stxlib::sleep_for(Duration::milliseconds(1));
    }
    CHECK(thread.diagnostics().preempt_pc != 0);
#endif
    spin.release.store(1, std::memory_order_release);
    CHECK(wait_reclaimed(thread));
    const ManagedThreadDiagnostics seen = thread.diagnostics();
    CHECK(seen.state == ManagedThreadState::killed);
    CHECK(seen.reason == ManagedThreadReason::condemned);
}

// Parked in an STXlib sleep: a safe point.
void sleeps_forever(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    (*static_cast<Spin*>(context)).reached.store(1, std::memory_order_release);
    park_at_safe_point();
}

// Calls its heartbeat and its stop point in a loop that never ends.
void beats_forever(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Spin& spin = *static_cast<Spin*>(context);
    spin.reached.store(1, std::memory_order_release);
    for (;;) {
        ManagedThread::heartbeat();
        static_cast<void>(ManagedThread::stop_point());
    }
}

// Each safe point takes a condemned run there: killed, never abandoned
// for long.
void safe_points_kill() {
    ManagedThread::Entry entries[] = {&sleeps_forever, &beats_forever};
    for (ManagedThread::Entry entry : entries) {
        Spin spin;
        ManagedThread thread;
        CHECK(thread.start(entry, &spin, ManagedThreadBudget{}).succeeded());
        CHECK(wait_flag(spin.reached));
        thread.condemn();
        CHECK(wait_reclaimed(thread));
        const ManagedThreadDiagnostics seen = thread.diagnostics();
        CHECK(seen.state == ManagedThreadState::killed);
        CHECK(seen.reason == ManagedThreadReason::condemned);
    }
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

// A thread-local object that owns a block of the run's arena and releases
// it as its thread ends: after the run's root, and before the host reports
// the thread's end (managed_thread.hpp, await_end), whatever the order of
// the host's thread-exit code.
class ThreadBlock final {
public:
    ThreadBlock() noexcept : block_(stxlib::memory::allocate(4096, 16)) {}
    ~ThreadBlock() { stxlib::memory::release(block_); }
    ThreadBlock(const ThreadBlock&) = delete;
    ThreadBlock& operator=(const ThreadBlock&) = delete;
    [[nodiscard]] bool made() const noexcept { return block_ != nullptr; }

private:
    void* block_{nullptr};
};

void keeps_a_thread_block(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    thread_local ThreadBlock kept{};
    (*static_cast<Spin*>(context)).reached.store(kept.made() ? 1 : 2, std::memory_order_release);
}

// The class: the capacity, full. slot_count starts of the test's own runs
// all succeed, and one more is refused at once with no_free_slot. The
// program's first case, before any run: a run awaited (await_end) frees
// its slot when its owner lets go, but the other cases let runs go once
// reclaimed() says so, and such a run's thread may still be leaving its
// slot (starts_below_capacity_never_refused fills the range after awaited
// runs).
void capacity_fills_then_refuses() {
    const stxlib::u32 count = stxlib::default_managed_thread_configuration().slot_count;
    Spin spins[stxlib::maximum_managed_thread_slots];
    ManagedThread threads[stxlib::maximum_managed_thread_slots];
    for (stxlib::u32 index = 0; index < count; ++index) {
        CHECK(threads[index].start(&sleeps_forever, &spins[index], ManagedThreadBudget{}).succeeded());
    }
    Spin over;
    ManagedThread refused;
    const stxlib::OperationStatus beyond = refused.start(&sleeps_forever, &over, ManagedThreadBudget{});
    CHECK(beyond.failed());
    if (beyond.failed()) {
        CHECK((*beyond.error()).kind() == stxlib::ErrorKind::limit_exceeded);
        CHECK((*beyond.error()).code() == static_cast<stxlib::u32>(stxlib::ManagedThreadFailure::no_free_slot));
    }
    for (stxlib::u32 index = 0; index < count; ++index) threads[index].condemn();
    for (stxlib::u32 index = 0; index < count; ++index) CHECK(wait_reclaimed(threads[index]));
}

// The class: awaited runs never cost a later start. Back to back, each
// run's end awaited before the next start, runs that ended with
// thread-local blocks still out never refuse a start (the start frees a
// finished slot itself); and once they are all let go, slot_count runs
// started at once all succeed, since an awaited run holds nothing of its
// slot (its thread gone, its thread-local block back and its arena
// reclaimed) by the time its owner lets go.
void starts_below_capacity_never_refused() {
    for (int round = 0; round < 128; ++round) {
        Spin spin;
        ManagedThread thread;
        const bool started = thread.start(&keeps_a_thread_block, &spin, ManagedThreadBudget{}).succeeded();
        CHECK(started);
        if (!started) continue;
        thread.await_end();
        CHECK(thread.reclaimed());
        CHECK(spin.reached.load(std::memory_order_acquire) == 1);
    }
    const stxlib::u32 count = stxlib::default_managed_thread_configuration().slot_count;
    Spin spins[stxlib::maximum_managed_thread_slots];
    ManagedThread threads[stxlib::maximum_managed_thread_slots];
    for (stxlib::u32 index = 0; index < count; ++index) {
        CHECK(threads[index].start(&sleeps_forever, &spins[index], ManagedThreadBudget{}).succeeded());
    }
    for (stxlib::u32 index = 0; index < count; ++index) threads[index].condemn();
    for (stxlib::u32 index = 0; index < count; ++index) {
        threads[index].await_end();
        CHECK(threads[index].reclaimed());
    }
}

// A run's thread whose thread_local destructor blocks until the test lets
// it go: the content holding its own thread's end. Only the thread that
// made the object waits (an implementation may make a thread_local on every
// thread, as the windows-msvc startup does; thread_records_tests.cpp).
struct ExitGate final {
    std::atomic<int> parked{0};
    std::atomic<int> release{0};
};
ExitGate exit_gate;
constinit thread_local bool blocks_on_this_thread = false;

class BlocksAtExit final {
public:
    BlocksAtExit() noexcept = default;
    ~BlocksAtExit() {
        if (!blocks_on_this_thread) return;
        exit_gate.parked.store(1, std::memory_order_release);
        while (exit_gate.release.load(std::memory_order_acquire) == 0) stxlib::sleep_for(Duration::milliseconds(1));
    }
    BlocksAtExit(const BlocksAtExit&) = delete;
    BlocksAtExit& operator=(const BlocksAtExit&) = delete;
};

void blocks_at_exit(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    blocks_on_this_thread = true;
    thread_local BlocksAtExit held{};
    static_cast<void>(&held);
    (*static_cast<Spin*>(context)).reached.store(1, std::memory_order_release);
}

// The class: content that holds its own thread's end (a thread_local or key
// destructor that blocks) never stalls the supervisor or a start. While it
// blocks, its slot stays held: a fill at capacity starts every other slot
// and is refused at once for the last, and the supervisor still condemns
// the fill's runs by their deadlines. Once it is let go, the owner's wait
// returns and the slot frees.
void blocked_thread_end_never_stalls_reapers() {
    const stxlib::u32 count = stxlib::default_managed_thread_configuration().slot_count;
    exit_gate.parked.store(0, std::memory_order_relaxed);
    exit_gate.release.store(0, std::memory_order_relaxed);
    Spin first;
    ManagedThread blocked;
    CHECK(blocked.start(&blocks_at_exit, &first, ManagedThreadBudget{}).succeeded());
    CHECK(wait_flag(exit_gate.parked));
    CHECK(wait_reclaimed(blocked));
    Spin spins[stxlib::maximum_managed_thread_slots];
    ManagedThread threads[stxlib::maximum_managed_thread_slots];
    ManagedThreadBudget budget{};
    budget.deadline = Duration::milliseconds(50);
    bool started[stxlib::maximum_managed_thread_slots]{};
    stxlib::u32 refused = 0;
    const IntervalTime began = IntervalTime::now();
    for (stxlib::u32 index = 0; index < count; ++index) {
        const stxlib::OperationStatus status = threads[index].start(&sleeps_forever, &spins[index], budget);
        started[index] = status.succeeded();
        if (status.failed()) {
            refused = refused + 1;
            CHECK((*status.error()).code() == static_cast<stxlib::u32>(stxlib::ManagedThreadFailure::no_free_slot));
        }
    }
    CHECK(IntervalTime::now().since(began) < Duration::milliseconds(500));
    CHECK(refused == 1);
    // The supervisor goes on: each started run is condemned by its deadline.
    for (stxlib::u32 index = 0; index < count; ++index) {
        if (!started[index]) continue;
        CHECK(wait_let_go(threads[index]));
        CHECK(threads[index].diagnostics().reason == ManagedThreadReason::deadline);
    }
    exit_gate.release.store(1, std::memory_order_release);
    blocked.await_end();
    CHECK(blocked.diagnostics().thread_gone == 1);
    // Let go: its slot frees, so one more start succeeds while the fill's
    // runs are still held.
    blocked = ManagedThread{};
    Spin after;
    ManagedThread again;
    CHECK(again.start(&returns, &after, ManagedThreadBudget{}).succeeded());
    again.await_end();
    for (stxlib::u32 index = 0; index < count; ++index) threads[index].await_end();
}

// Every run stuck at once, half of them spinning and half parked: the
// supervisor still condemns each by its deadline (it never waits on
// content), kills the parked ones, abandons the spinning ones, and those
// are reclaimed once they return.
void supervisor_outlives_stuck_runs() {
    const stxlib::u32 count = stxlib::default_managed_thread_configuration().slot_count;
    Spin spins[stxlib::maximum_managed_thread_slots];
    ManagedThread threads[stxlib::maximum_managed_thread_slots];
    ManagedThreadBudget budget{};
    budget.deadline = Duration::milliseconds(100);
    for (stxlib::u32 index = 0; index < count; ++index) {
        const ManagedThread::Entry entry = index % 2 == 0 ? &spin_until_released : &sleeps_forever;
        CHECK(threads[index].start(entry, &spins[index], budget).succeeded());
    }
    for (stxlib::u32 index = 0; index < count; ++index) {
        CHECK(wait_let_go(threads[index]));
        if (index % 2 == 0) {
            CHECK(threads[index].state() == ManagedThreadState::abandoned_unsafe);
        } else {
            CHECK(wait_reclaimed(threads[index]));
            CHECK(threads[index].state() == ManagedThreadState::killed);
        }
        CHECK(threads[index].diagnostics().reason == ManagedThreadReason::deadline);
    }
    for (stxlib::u32 index = 0; index < count; index += 2) spins[index].release.store(1, std::memory_order_release);
    for (stxlib::u32 index = 0; index < count; index += 2) {
        CHECK(wait_reclaimed(threads[index]));
        CHECK(threads[index].state() == ManagedThreadState::killed);
    }
}

// The heartbeat budget and the beats against it. The claims are read from
// what the slot recorded, not from how long anything took, so a loaded
// host (a thread not run for longer than the budget) cannot fail them:
//   - beating keeps the run alive: the slot's last heartbeat, the time it
//     records at each beat, passes the time the run's content began (which
//     it records itself, after the slot's own first heartbeat) by twice
//     the budget while the run is still running, so the run outlived the
//     budget on its beats;
//   - a missed heartbeat kills: released, the run parks at a safe point
//     that never beats, and is killed there for heartbeat_missed.
// A round in which the run was condemned while still beating says nothing,
// and is run again, only when the run's own record shows the host lost it
// a beat: the longest time between two of its beats, which it records just
// before each beat (the one it is killed at included), passed the budget.
// A run condemned while every gap stayed inside the budget fails: the
// supervisor took a live run. A run killed at its first beat has no gap of
// its own to read (its start on its thread precedes its content), so that
// round is run again too. A heartbeat that is not recorded never moves
// the last heartbeat on, so every round fails. When every round lost a
// beat to the host, nothing was shown either way: the program ends with
// ctest's skip code (skip_return_code; SKIP_RETURN_CODE in CMakeLists.txt)
// once its other checks pass, so the summary shows it skipped, not passed;
// a loaded host whole-set run (w8, load 12-18) lost all 4 rounds of the old
// count. The control, a run that never beats, shows the reading: its last
// heartbeat stays before its content's beginning, and it is killed for
// heartbeat_missed. The only waits on time are reclaim_limit's, 25 budgets
// long.
constexpr int skip_return_code = 77;
bool heartbeat_inconclusive = false;
constexpr Duration beat_budget = Duration::milliseconds(200);
constexpr Duration beat_interval = Duration::milliseconds(5);
constexpr Duration beats_alive = Duration::milliseconds(400);
constexpr int beat_rounds = 8;

struct Beats final {
    std::atomic<int> reached{0};
    std::atomic<int> release{0};
    std::atomic<int> parked{0};
    std::atomic<int> beats{0};
    // When the content began (IntervalTime nanoseconds).
    std::atomic<stxlib::i64> began{0};
    // The longest time between two beats (or the beginning and the first),
    // recorded before each beat.
    std::atomic<stxlib::i64> longest_gap{0};
};

// Beats until released, then parks without beating.
void beats_until_released(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Beats& run = *static_cast<Beats*>(context);
    run.began.store(IntervalTime::now().count_nanoseconds(), std::memory_order_relaxed);
    run.reached.store(1, std::memory_order_release);
    stxlib::i64 previous = run.began.load(std::memory_order_relaxed);
    while (run.release.load(std::memory_order_acquire) == 0) {
        const stxlib::i64 now = IntervalTime::now().count_nanoseconds();
        if (now - previous > run.longest_gap.load(std::memory_order_relaxed)) {
            run.longest_gap.store(now - previous, std::memory_order_relaxed);
        }
        previous = now;
        ManagedThread::heartbeat();
        run.beats.fetch_add(1, std::memory_order_relaxed);
        stxlib::sleep_for(beat_interval);
    }
    run.parked.store(1, std::memory_order_release);
    park_at_safe_point();
}

// The control's run: never beats.
void never_beats(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Beats& run = *static_cast<Beats*>(context);
    run.began.store(IntervalTime::now().count_nanoseconds(), std::memory_order_relaxed);
    run.reached.store(1, std::memory_order_release);
    run.parked.store(1, std::memory_order_release);
    park_at_safe_point();
}

enum class BeatRound { kept_alive_then_killed, lost_a_beat, failed };

BeatRound round_failed(const char* const why) {
    std::printf("missed_heartbeat_is_killed: a round failed: %s\n", why);
    return BeatRound::failed;
}

BeatRound beat_round() {
    Beats run;
    ManagedThread thread;
    ManagedThreadBudget budget{};
    budget.heartbeat = beat_budget;
    if (!thread.start(&beats_until_released, &run, budget).succeeded()) return round_failed("the run did not start");
    if (!wait_flag(run.reached)) return round_failed("the content was not reached");
    const IntervalTime began = IntervalTime::from_nanoseconds(run.began.load(std::memory_order_relaxed));
    // Waits until the recorded heartbeat is twice the budget past the
    // content's beginning, or the run is condemned.
    bool alive_past_budget = false;
    const IntervalTime waited = IntervalTime::now();
    while (!(reclaim_limit < IntervalTime::now().since(waited))) {
        const ManagedThreadDiagnostics seen = thread.diagnostics();
        if (seen.state != ManagedThreadState::running) break;
        if (began < seen.last_heartbeat && beats_alive < seen.last_heartbeat.since(began)) {
            alive_past_budget = true;
            break;
        }
        stxlib::sleep_for(Duration::milliseconds(5));
    }
    run.release.store(1, std::memory_order_release);
    if (!wait_reclaimed(thread)) return round_failed("not reclaimed within reclaim_limit");
    const ManagedThreadDiagnostics seen = thread.diagnostics();
    if (seen.state != ManagedThreadState::killed || seen.reason != ManagedThreadReason::heartbeat_missed) {
        return round_failed("not killed for heartbeat_missed");
    }
    if (alive_past_budget && run.parked.load(std::memory_order_acquire) == 1) {
        return BeatRound::kept_alive_then_killed;
    }
    // Condemned while beating: a lost beat only if beats were recorded and
    // the run's own record shows a gap past the budget.
    // Killed at its first beat, the run recorded no gap it can vouch for:
    // the time from its start on its thread (the slot's stamp, in run_slot)
    // to its content's beginning is not its to record. That round cannot
    // tell a lost beat from a wrong kill, so it is run again.
    const int beats = run.beats.load(std::memory_order_relaxed);
    const bool host_lost_a_beat =
        beats == 0 || beat_budget.count_nanoseconds() < run.longest_gap.load(std::memory_order_relaxed);
    if (host_lost_a_beat) {
        std::printf("missed_heartbeat_is_killed: a round lost a beat to the host "
                    "(longest gap %lld ms, budget %lld ms)\n",
                    static_cast<long long>(run.longest_gap.load(std::memory_order_relaxed) / 1000000),
                    static_cast<long long>(beat_budget.count_nanoseconds() / 1000000));
        return BeatRound::lost_a_beat;
    }
    std::printf("missed_heartbeat_is_killed: condemned while beating with every gap inside the budget: alive past "
                "budget %d, parked %d, beats %d, longest gap %lld ms\n",
                alive_past_budget ? 1 : 0, run.parked.load(std::memory_order_acquire),
                run.beats.load(std::memory_order_relaxed),
                static_cast<long long>(run.longest_gap.load(std::memory_order_relaxed) / 1000000));
    return BeatRound::failed;
}

// A missed heartbeat condemns, and the run, parked at a safe point, is
// killed; the beats before it kept the run alive past the budget.
void missed_heartbeat_is_killed() {
    BeatRound result = BeatRound::lost_a_beat;
    for (int round = 0; round < beat_rounds && result == BeatRound::lost_a_beat; ++round) result = beat_round();
    if (result == BeatRound::lost_a_beat) {
        std::printf("skipped: missed_heartbeat_is_killed: the host lost a beat in all %d rounds\n", beat_rounds);
        heartbeat_inconclusive = true;
    } else {
        CHECK(result == BeatRound::kept_alive_then_killed);
    }

    Beats control;
    ManagedThread thread;
    ManagedThreadBudget budget{};
    budget.heartbeat = beat_budget;
    CHECK(thread.start(&never_beats, &control, budget).succeeded());
    CHECK(wait_reclaimed(thread));
    const ManagedThreadDiagnostics seen = thread.diagnostics();
    CHECK(control.parked.load(std::memory_order_acquire) == 1);
    CHECK(seen.state == ManagedThreadState::killed);
    CHECK(seen.reason == ManagedThreadReason::heartbeat_missed);
    CHECK(seen.last_heartbeat <= IntervalTime::from_nanoseconds(control.began.load(std::memory_order_relaxed)));
}

#if !defined(__EMSCRIPTEN__)
void faults(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    static_cast<void>(context);
    volatile int* volatile target = nullptr;
    *target = 1;
}

// A fault in the content is the run's crash, not the process's; it is no
// safe point, so the run is abandoned (let go, never reclaimed). Each
// crash keeps its slot, so the rounds are few.
void crash_is_abandoned() {
    for (int round = 0; round < 2; ++round) {
        ManagedThread thread;
        CHECK(thread.start(&faults, nullptr, ManagedThreadBudget{}).succeeded());
        CHECK(wait_let_go(thread));
        const ManagedThreadDiagnostics seen = thread.diagnostics();
        CHECK(seen.state == ManagedThreadState::crashed_abandoned);
        CHECK(!thread.reclaimed());
        CHECK(seen.reason == ManagedThreadReason::crash);
        CHECK(seen.crash_code != 0);
    }
}

// The class: await_end returns for every way a run ends for good (it
// returned, it was killed at a safe point, it crashed and was abandoned),
// and by then the run is let go, so the owner's release condemns nothing.
void await_end_returns_at_every_end() {
    {
        Spin spin;
        ManagedThread thread;
        CHECK(thread.start(&returns, &spin, ManagedThreadBudget{}).succeeded());
        thread.await_end();
        CHECK(thread.state() == ManagedThreadState::ended);
    }
    {
        Spin spin;
        ManagedThread thread;
        CHECK(thread.start(&sleeps_forever, &spin, ManagedThreadBudget{}).succeeded());
        CHECK(wait_flag(spin.reached));
        thread.condemn();
        thread.await_end();
        CHECK(thread.state() == ManagedThreadState::killed);
    }
    {
        ManagedThread thread;
        CHECK(thread.start(&faults, nullptr, ManagedThreadBudget{}).succeeded());
        thread.await_end();
        CHECK(thread.state() == ManagedThreadState::crashed_abandoned);
    }
    ManagedThread unstarted;
    unstarted.await_end();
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

// A run inside a system call STXlib issued (a blocking read) is taken
// there, and the pipe's ends it opened are closed.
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
    park_at_safe_point();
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
        CHECK(seen.handles_refused == 0);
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
    park_at_safe_point();
}

// A RobustMutex held at the kill (a run parked at a safe point while it
// holds one) is broken, not lost: the next lock takes it and reports torn
// until marked consistent.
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
    park_at_safe_point();
}

// A held Mutex is never cut: the run is abandoned while it holds one, its
// unlock is no safe point, and it is taken at the next safe point, which
// leaves the Mutex whole.
void plain_lock_is_never_cut() {
    Held held;
    ManagedThread thread;
    CHECK(thread.start(&holds_plain, &held, ManagedThreadBudget{}).succeeded());
    CHECK(wait_flag(held.reached));
    thread.condemn();
    CHECK(wait_let_go(thread));
    CHECK(thread.state() == ManagedThreadState::abandoned_unsafe);
    held.release.store(1, std::memory_order_release);
    CHECK(wait_reclaimed(thread));
    CHECK(thread.state() == ManagedThreadState::killed);
    CHECK(held.plain.try_lock());
    held.plain.unlock();
}

#if !defined(__EMSCRIPTEN__)
struct Crashing final {
    stxlib::Mutex plain;
};

void faults_holding_plain(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Crashing& crashing = *static_cast<Crashing*>(context);
    stxlib::ScopedLock lock(crashing.plain);
    volatile int* volatile target = nullptr;
    *target = 1;
}

// Any lock a crashed holder left, whoever takes it next: broken and let
// go by the abandoned crash on its own thread, so taken, never a
// fail-fast, and torn for each until one marks the state consistent.
void plain_lock_left_by_a_crash_is_torn() {
    Crashing crashing;
    ManagedThread thread;
    CHECK(thread.start(&faults_holding_plain, &crashing, ManagedThreadBudget{}).succeeded());
    CHECK(wait_let_go(thread));
    CHECK(thread.state() == ManagedThreadState::crashed_abandoned);
    CHECK(thread.diagnostics().locks_broken >= 1);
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
    park_at_safe_point();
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
    if (!stxlib_tests::threads_available) {
        // No ManagedThread can run, so the instantiation refuses
        // (managed_thread_emscripten.cpp, reserve).
        CHECK(stxlib::instantiate_managed_threads(stxlib::default_managed_thread_configuration()).failed());
        CHECK(!ManagedThread::on_managed_thread());
        static_cast<void>(stxlib_tests::skipped_without_threads("managed_thread: every run"));
        return stxlib_tests::finish("managed_thread");
    }
    CHECK(stxlib::instantiate_managed_threads(stxlib::default_managed_thread_configuration()).succeeded());
    CHECK(!ManagedThread::on_managed_thread());
    // First: the range is wholly free only before any run.
    capacity_fills_then_refuses();
    spin_is_abandoned_then_reclaimed();
    safe_points_kill();
    return_is_ended_and_slots_reuse();
    starts_below_capacity_never_refused();
    blocked_thread_end_never_stalls_reapers();
    supervisor_outlives_stuck_runs();
    missed_heartbeat_is_killed();
#if !defined(__EMSCRIPTEN__)
    late_return_is_killed();
    every_handle_passes_the_ledger();
#endif
    condition_wait_is_killed();
    robust_lock_is_torn();
    plain_lock_is_never_cut();
    allocations_reclaim_to_zero();
    returned_blocks_outlive_the_run();
    call_overrun_is_reported();
#if !defined(__EMSCRIPTEN__)
    // Last: an abandoned crash keeps its slot for the process's life.
    crash_is_abandoned();
    await_end_returns_at_every_end();
    plain_lock_left_by_a_crash_is_torn();
#endif
    const int status = stxlib_tests::finish("managed_thread");
    // A failed check fails; a run whose only gap is the inconclusive
    // heartbeat claim is a skip.
    if (status == 0 && heartbeat_inconclusive) return skip_return_code;
    return status;
}
