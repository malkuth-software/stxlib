// Tests of trampolines with revocation (include/stxlib/trampoline.hpp).
// The concurrent case checks the ordering property revoke promises (it does
// not return before a running invocation has left) on one interleaving the
// test forces, and a stale caller racing a self-revocation (core-01-F2) over
// many rounds; tests, not proofs (proofs/REPORT.md).

#include "stxlib/boundary.hpp"

#include "test_support.hpp"
#include "threads_available.hpp"

#include <atomic>
#include <chrono>
#include <functional>
#include <stdexcept>
#include <thread>

namespace {

struct Counter final {
    int total{0};

    stxlib::OperationStatus operator()(int& amount) {
        total = total + amount;
        return stxlib::OperationStatus::success();
    }
};

using CounterTrampolines = stxlib::Trampolines<Counter>;

CounterTrampolines make_counters(const stxlib::usize capacity) {
    stxlib::OperationResult<CounterTrampolines> made = CounterTrampolines::create("stxlib.tests.trampoline", capacity);
    STXLIB_REQUIRE(made.succeeded(), "creating the test table");
    CounterTrampolines result = static_cast<stxlib::OperationResult<CounterTrampolines>&&>(made).take_value();
    return result;
}

stxlib::TrampolineHandle attach_or_fail(CounterTrampolines& table, Counter& counter) {
    stxlib::OperationResult<stxlib::TrampolineHandle> attached = table.attach(counter);
    STXLIB_REQUIRE(attached.succeeded(), "attaching a test target");
    const stxlib::TrampolineHandle handle = *attached.value();
    return handle;
}

void capacities_are_checked() {
    const stxlib::OperationResult<stxlib::TrampolineTable> empty = stxlib::TrampolineTable::create(0);
    CHECK(empty.failed() && (*empty.error()).kind() == stxlib::ErrorKind::invalid_argument);
    const stxlib::OperationResult<stxlib::TrampolineTable> too_big =
        stxlib::TrampolineTable::create(stxlib::trampoline_capacity_limit + 1);
    CHECK(too_big.failed());
    stxlib::OperationResult<stxlib::TrampolineTable> largest =
        stxlib::TrampolineTable::create(stxlib::trampoline_capacity_limit);
    CHECK(largest.succeeded() && (*largest.value()).capacity() == stxlib::trampoline_capacity_limit);
}

void invoke_revoke_and_reissue() {
    CounterTrampolines table = make_counters(1);
    Counter first;
    const stxlib::TrampolineHandle handle = attach_or_fail(table, first);
    CHECK(handle.present());
    const stxlib::TrampolineHandle round_trip = stxlib::TrampolineHandle::from_context(handle.as_context());
    CHECK(round_trip == handle);

    int amount = 5;
    CHECK(table.invoke(round_trip, amount).succeeded());
    CHECK(first.total == 5);

    Counter second;
    const stxlib::OperationResult<stxlib::TrampolineHandle> full = table.attach(second);
    CHECK(full.failed() && (*full.error()).kind() == stxlib::ErrorKind::limit_exceeded);

    stxlib::OperationResult<stxlib::Revocation> revoked = table.revoke(handle);
    CHECK(revoked.succeeded() && *revoked.value() == stxlib::Revocation::completed);
    const stxlib::OperationStatus after = table.invoke(handle, amount);
    CHECK(after.failed());
    CHECK(first.total == 5);
    const stxlib::OperationResult<stxlib::Revocation> again = table.revoke(handle);
    CHECK(again.failed() && (*again.error()).kind() == stxlib::ErrorKind::stale_identity);

    const stxlib::TrampolineHandle reissued = attach_or_fail(table, second);
    CHECK(reissued != handle);
    const stxlib::OperationStatus stale = table.invoke(handle, amount);
    CHECK(stale.failed() && (*stale.error()).kind() == stxlib::ErrorKind::stale_identity);
    CHECK(table.invoke(reissued, amount).succeeded());
    CHECK(second.total == 5 && first.total == 5);

    const stxlib::OperationStatus null_context = table.invoke(stxlib::TrampolineHandle::from_context(nullptr), amount);
    CHECK(null_context.failed() && (*null_context.error()).kind() == stxlib::ErrorKind::stale_identity);
    const stxlib::OperationStatus out_of_table = table.invoke(stxlib::TrampolineHandle::from_value((1ULL << 16) | 9),
                                                              amount);
    CHECK(out_of_table.failed());
}

// Pointer width: every handle fits the context pointer (the slot index in
// as few bits as the table needs, the rest generation, capped at 2^48 - 1),
// and a slot retires after its last generation instead of reissuing an old
// handle (A-stxlib-include-01-F10). The exhaustion is run where the limit
// is small: wasm32, on a table of trampoline_capacity_limit slots (65535
// attachments); a small table there takes far more, and on 64-bit targets
// every table takes 2^48 - 1, so only the largest handle's round trip is
// run.
void handles_fit_the_pointer_width() {
    constexpr unsigned pointer_bits = 8 * sizeof(void*);
    static_assert(stxlib::trampoline_generation_limit ==
                  (1ULL << (pointer_bits - stxlib::trampoline_index_bits)) - 1 ||
                  stxlib::trampoline_generation_limit == (1ULL << 48) - 1);
    const stxlib::u64 largest_value =
        (stxlib::trampoline_generation_limit << stxlib::trampoline_index_bits) | 0xffffULL;
    const stxlib::TrampolineHandle largest = stxlib::TrampolineHandle::from_value(largest_value);
    CHECK(stxlib::TrampolineHandle::from_context(largest.as_context()) == largest);

    // A small table's slots take more generations where the pointer is
    // narrow: 1 index bit for 1 slot, so 2^31 - 1 on wasm32.
    CounterTrampolines small = make_counters(1);
    if constexpr (pointer_bits < 64) {
        CHECK(small.generation_limit() == (1ULL << (pointer_bits - 1)) - 1);
    } else {
        CHECK(small.generation_limit() == (1ULL << 48) - 1);
    }
    CounterTrampolines table = make_counters(stxlib::trampoline_capacity_limit);
    CHECK(table.generation_limit() == stxlib::trampoline_generation_limit);
    int amount = 1;
    // A generation past the limit is never a handle of this table.
    if constexpr (pointer_bits < 64) {
        const stxlib::TrampolineHandle beyond =
            stxlib::TrampolineHandle::from_value((stxlib::trampoline_generation_limit + 1) << stxlib::trampoline_index_bits);
        const stxlib::OperationStatus refused = table.invoke(beyond, amount);
        CHECK(refused.failed() && (*refused.error()).kind() == stxlib::ErrorKind::stale_identity);
    }
    if constexpr (stxlib::trampoline_generation_limit > 70000) return;

    Counter counter;
    stxlib::TrampolineHandle previous{};
    bool all_attached = true;
    bool all_round_trips = true;
    for (stxlib::u64 attachment = 0; attachment < stxlib::trampoline_generation_limit; ++attachment) {
        stxlib::OperationResult<stxlib::TrampolineHandle> attached = table.attach(counter);
        if (attached.failed()) {
            all_attached = false;
            break;
        }
        const stxlib::TrampolineHandle handle = *attached.value();
        if (stxlib::TrampolineHandle::from_context(handle.as_context()) != handle || handle == previous) {
            all_round_trips = false;
        }
        previous = handle;
        const stxlib::OperationResult<stxlib::Revocation> revoked = table.revoke(handle);
        if (revoked.failed()) {
            all_attached = false;
            break;
        }
    }
    CHECK(all_attached);
    CHECK(all_round_trips);
    CHECK((previous.value() >> stxlib::trampoline_index_bits) == stxlib::trampoline_generation_limit);
    CHECK((previous.value() & 0xffffULL) == 0);
    // Slot 0 is retired: the next attachment takes slot 1, and the old
    // handle stays stale.
    const stxlib::OperationResult<stxlib::TrampolineHandle> next_slot = table.attach(counter);
    CHECK(next_slot.succeeded() && ((*next_slot.value()).value() & 0xffffULL) == 1);
    if (next_slot.succeeded()) CHECK(table.revoke(*next_slot.value()).succeeded());
    const stxlib::OperationStatus stale = table.invoke(previous, amount);
    CHECK(stale.failed());
    CHECK(counter.total == 0);
}

// A target that revokes its own handle while it runs.
struct SelfRevoker final {
    stxlib::Trampolines<SelfRevoker>* table{nullptr};
    stxlib::TrampolineHandle handle{};
    bool deferred{false};

    stxlib::OperationStatus operator()() {
        stxlib::OperationResult<stxlib::Revocation> revoked = (*table).revoke(handle);
        deferred = revoked.succeeded() && *revoked.value() == stxlib::Revocation::deferred;
        return stxlib::OperationStatus::success();
    }
};

void self_revocation_is_deferred() {
    stxlib::OperationResult<stxlib::Trampolines<SelfRevoker>> made =
        stxlib::Trampolines<SelfRevoker>::create("stxlib.tests.trampoline", 1);
    CHECK(made.succeeded());
    stxlib::Trampolines<SelfRevoker> table =
        static_cast<stxlib::OperationResult<stxlib::Trampolines<SelfRevoker>>&&>(made).take_value();
    SelfRevoker revoker;
    stxlib::OperationResult<stxlib::TrampolineHandle> attached = table.attach(revoker);
    CHECK(attached.succeeded());
    revoker.table = &table;
    revoker.handle = *attached.value();
    CHECK(table.invoke(revoker.handle).succeeded());
    CHECK(revoker.deferred);
    CHECK(table.invoke(revoker.handle).failed());
    // The one slot was released when the invocation left, so it can be
    // attached again (capacity 1).
    SelfRevoker next;
    CHECK(table.attach(next).succeeded());
}

// Calls a stale handle until told to stop: each refused enter announces
// itself on the slot before it reads the state.
struct StaleCaller final {
    stxlib::Trampolines<SelfRevoker>* table{nullptr};
    stxlib::TrampolineHandle handle{};
    std::atomic<bool> stop{false};
    std::atomic<bool> running{false};

    void operator()() {
        running.store(true);
        while (!stop.load()) static_cast<void>((*table).invoke(handle));
    }
};

// A-stxlib-core-01-F2: a refused enter with a stale handle that is the last
// to leave after a self-revocation must still free the slot. Before the
// fix it freed only its own (older) generation, stranding the revoked slot
// for good: a capacity-1 table then refused every attach. The interleaving
// is a race, so it is tried many times; a stranded slot never recovers, so
// one stranding fails the attach that follows.
void stale_enter_does_not_strand_a_self_revocation() {
    if (stxlib_tests::skipped_without_threads("trampoline: stale_enter_does_not_strand_a_self_revocation")) return;
    stxlib::OperationResult<stxlib::Trampolines<SelfRevoker>> made =
        stxlib::Trampolines<SelfRevoker>::create("stxlib.tests.trampoline", 1);
    CHECK(made.succeeded());
    if (made.failed()) return;
    stxlib::Trampolines<SelfRevoker> table =
        static_cast<stxlib::OperationResult<stxlib::Trampolines<SelfRevoker>>&&>(made).take_value();
    SelfRevoker first;
    stxlib::OperationResult<stxlib::TrampolineHandle> attached = table.attach(first);
    CHECK(attached.succeeded());
    if (attached.failed()) return;
    const stxlib::TrampolineHandle stale = *attached.value();
    CHECK(table.revoke(stale).succeeded());

    StaleCaller caller;
    caller.table = &table;
    caller.handle = stale;
    std::thread calling(std::ref(caller));
    while (!caller.running.load()) std::this_thread::yield();
    bool every_attach = true;
    for (int round = 0; round < 4000 && every_attach; ++round) {
        SelfRevoker revoker;
        // The stale caller may hold the just-freed slot's count for a moment
        // (it is revoked until its enter departs), so attach is retried for
        // up to two seconds; a stranded slot stays revoked past that.
        const std::chrono::steady_clock::time_point deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(2);
        bool placed = false;
        for (;;) {
            const stxlib::OperationResult<stxlib::TrampolineHandle> next = table.attach(revoker);
            if (next.succeeded()) {
                revoker.handle = *next.value();
                placed = true;
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline) break;
            std::this_thread::yield();
        }
        if (!placed) {
            every_attach = false;
            break;
        }
        revoker.table = &table;
        CHECK(table.invoke(revoker.handle).succeeded());
        CHECK(revoker.deferred);
    }
    caller.stop.store(true);
    calling.join();
    CHECK(every_attach);
}

// A target that re-enters its own trampoline, to the nesting limit.
struct Nester final {
    stxlib::Trampolines<Nester>* table{nullptr};
    stxlib::TrampolineHandle handle{};
    stxlib::usize depth{0};
    stxlib::usize deepest{0};
    bool refused_at_limit{false};

    stxlib::OperationStatus operator()() {
        depth = depth + 1;
        if (depth > deepest) deepest = depth;
        const stxlib::OperationStatus inner = (*table).invoke(handle);
        if (inner.failed() && (*inner.error()).kind() == stxlib::ErrorKind::limit_exceeded) refused_at_limit = true;
        depth = depth - 1;
        return stxlib::OperationStatus::success();
    }
};

void nesting_is_bounded() {
    stxlib::OperationResult<stxlib::Trampolines<Nester>> made =
        stxlib::Trampolines<Nester>::create("stxlib.tests.trampoline", 1);
    stxlib::Trampolines<Nester> table =
        static_cast<stxlib::OperationResult<stxlib::Trampolines<Nester>>&&>(made).take_value();
    Nester nester;
    stxlib::OperationResult<stxlib::TrampolineHandle> attached = table.attach(nester);
    nester.table = &table;
    nester.handle = *attached.value();
    CHECK(table.invoke(nester.handle).succeeded());
    CHECK(nester.deepest == stxlib::trampoline_nesting_limit);
    CHECK(nester.refused_at_limit);
    stxlib::OperationResult<stxlib::Revocation> revoked = table.revoke(nester.handle);
    CHECK(revoked.succeeded() && *revoked.value() == stxlib::Revocation::completed);
}

struct Thrower final {
    stxlib::OperationStatus operator()() { throw std::runtime_error("target failed"); }
};

void a_throwing_target_leaves_its_slot() {
    stxlib::OperationResult<stxlib::Trampolines<Thrower>> made =
        stxlib::Trampolines<Thrower>::create("stxlib.tests.trampoline", 1);
    stxlib::Trampolines<Thrower> table =
        static_cast<stxlib::OperationResult<stxlib::Trampolines<Thrower>>&&>(made).take_value();
    Thrower thrower;
    stxlib::OperationResult<stxlib::TrampolineHandle> attached = table.attach(thrower);
    const stxlib::TrampolineHandle handle = *attached.value();
    const stxlib::OperationStatus failed = table.invoke(handle);
    CHECK(failed.failed() && (*failed.error()).kind() == stxlib::ErrorKind::internal_failure);
    CHECK((*failed.error()).operation().name() == stxlib::TextView("stxlib.tests.trampoline"));
    // If the slot had not been left, this would wait forever.
    stxlib::OperationResult<stxlib::Revocation> revoked = table.revoke(handle);
    CHECK(revoked.succeeded() && *revoked.value() == stxlib::Revocation::completed);
}

// How long revoke_waits_for_a_running_invocation keeps its target inside
// the invocation after the revoking thread has started its revoke.
constexpr std::chrono::milliseconds revoke_window{50};

// A target that announces it is running and waits for permission to leave.
struct Blocker final {
    std::atomic<bool> entered{false};
    std::atomic<bool> may_leave{false};
    std::atomic<bool> left{false};

    stxlib::OperationStatus operator()() {
        entered.store(true);
        while (!may_leave.load()) std::this_thread::yield();
        left.store(true);
        return stxlib::OperationStatus::success();
    }
};

struct BlockerRun final {
    stxlib::Trampolines<Blocker>* table{nullptr};
    stxlib::TrampolineHandle handle{};
    bool succeeded{false};

    void operator()() {
        const stxlib::OperationStatus status = (*table).invoke(handle);
        succeeded = status.succeeded();
    }
};

struct RevokeRun final {
    stxlib::Trampolines<Blocker>* table{nullptr};
    stxlib::TrampolineHandle handle{};
    Blocker* blocker{nullptr};
    // Set just before revoke is called.
    std::atomic<bool> started{false};
    std::atomic<bool> done{false};
    bool left_before_return{false};
    bool completed{false};

    void operator()() {
        started.store(true);
        stxlib::OperationResult<stxlib::Revocation> revoked = (*table).revoke(handle);
        left_before_return = (*blocker).left.load();
        completed = revoked.succeeded() && *revoked.value() == stxlib::Revocation::completed;
        done.store(true);
    }
};

void revoke_waits_for_a_running_invocation() {
    if (stxlib_tests::skipped_without_threads("trampoline: revoke_waits_for_a_running_invocation")) return;
    stxlib::OperationResult<stxlib::Trampolines<Blocker>> made =
        stxlib::Trampolines<Blocker>::create("stxlib.tests.trampoline", 1);
    stxlib::Trampolines<Blocker> table =
        static_cast<stxlib::OperationResult<stxlib::Trampolines<Blocker>>&&>(made).take_value();
    Blocker blocker;
    stxlib::OperationResult<stxlib::TrampolineHandle> attached = table.attach(blocker);
    const stxlib::TrampolineHandle handle = *attached.value();

    BlockerRun run{&table, handle, false};
    std::thread invoking(std::ref(run));
    while (!blocker.entered.load()) std::this_thread::yield();

    RevokeRun revoke{&table, handle, &blocker};
    std::thread revoking(std::ref(revoke));
    // The target stays inside its invocation while the revoking thread
    // reaches revoke and has time to return from it: a revoke that did not
    // wait would have returned by then (security audit 2026-11-15,
    // B-stxlib-tests-proofs-02-F1). Sampled, as thread_pool_tests'
    // serialization is: 50 ms is long enough for a non-waiting revoke to
    // return (it makes one compare-exchange and one load). Only then may the
    // target leave.
    while (!revoke.started.load()) std::this_thread::yield();
    std::this_thread::sleep_for(revoke_window);
    const bool returned_early = revoke.done.load();
    CHECK(!blocker.left.load());
    blocker.may_leave.store(true);
    invoking.join();
    revoking.join();

    CHECK(!returned_early);
    CHECK(run.succeeded);
    CHECK(revoke.completed);
    CHECK(revoke.left_before_return);
    CHECK(table.invoke(handle).failed());
}

} // namespace

int main() {
    capacities_are_checked();
    invoke_revoke_and_reissue();
    handles_fit_the_pointer_width();
    self_revocation_is_deferred();
    stale_enter_does_not_strand_a_self_revocation();
    nesting_is_bounded();
    a_throwing_target_leaves_its_slot();
    revoke_waits_for_a_running_invocation();
    const int status = stxlib_tests::finish("stxlib trampolines");
    return status;
}
