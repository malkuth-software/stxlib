// The trace's reader (stxlib/tracing.hpp) beside a thread that goes on
// writing: every event it gives is whole, in order and on the clock.

#include "stxlib/clocks.hpp"
#include "stxlib/threads.hpp"
#include "stxlib/tracing.hpp"
#include "stxlib/tracing_marks.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>

using namespace stxlib;

namespace {

int failures = 0;

STXLIB_UNTRACED void check(const bool holds, const char* const what) {
    if (holds) return;
    ++failures;
    std::printf("FAILED %s\n", what);
}

volatile u64 turns = 2;
std::atomic<bool> stopping{false};
std::atomic<u64> worker_identity{0};

[[gnu::noinline]] u64 inner(const u64 seed) {
    u64 result = seed;
    for (u64 turn = 0; turn < turns; ++turn) result = result * 31 + turn;
    return result;
}

[[gnu::noinline]] u64 outer(const u64 seed) {
    u64 result = seed;
    for (u64 turn = 0; turn < turns; ++turn) result += inner(result);
    return result;
}

STXLIB_UNTRACED void work() {
    worker_identity.store(current_thread().value());
    volatile u64 sink = 0;
    while (!stopping.load(std::memory_order_relaxed)) sink = outer(sink);
}

[[nodiscard]] STXLIB_UNTRACED bool within(const uptr address, const uptr function) {
    return address >= function && address - function <= 64;
}

} // namespace

STXLIB_UNTRACED int main() {
    check(trace::trace_clock().now_ticks == 0, "no clock before the trace");
    const i64 before = IntervalTime::now().count_nanoseconds();
    if (!trace::begin_trace(0)) {
        std::printf("tracing did not start\n");
        return 1;
    }
    check(!trace::begin_trace(0), "a trace begins once");
    std::thread worker(work);
    const std::unique_ptr<trace::TraceEvent[]> events(new trace::TraceEvent[trace::trace_event_capacity]);
    const MutableView<trace::TraceEvent> room(events.get(), trace::trace_event_capacity);
    u64 given = 0;
    u64 wrapped = 0;
    for (u32 readings = 0; readings < 200;) {
        for (usize place = 0; place < trace::trace_thread_capacity; ++place) {
            const trace::TraceThreadReading reading = trace::read_trace_thread(place, room);
            if (reading.thread == 0 || reading.thread != worker_identity.load()) continue;
            ++readings;
            given += reading.given;
            wrapped += reading.first != 0 ? 1 : 0;
            check(reading.first + reading.given <= reading.recorded, "no more is given than was recorded");
            u64 last = 0;
            i64 depth = 0;
            u64 others = 0;
            for (usize index = 0; index < reading.given; ++index) {
                const trace::TraceEvent& event = room[index];
                if (event.ticks < last) check(false, "time does not go back");
                last = event.ticks;
                // The thread's own start, a function template of the C++
                // library made here, is traced too.
                if (!within(event.function, reinterpret_cast<uptr>(&inner)) &&
                    !within(event.function, reinterpret_cast<uptr>(&outer))) {
                    ++others;
                    continue;
                }
                const bool entered = event.kind == trace::TraceEventKind::entered;
                if (!entered && event.kind != trace::TraceEventKind::returned) check(false, "every call returned");
                depth += entered ? 1 : -1;
                // A reading may begin inside outer and inner.
                if (depth > 2 || depth < -2) check(false, "entries and returns pair");
            }
            check(others < 16, "an event names a function of the worker");
            if (failures > 8) std::quick_exit(1);
        }
    }
    stopping.store(true);
    worker.join();
    check(given != 0, "the worker's events are read");
    check(wrapped != 0, "the newest are kept");
    const trace::TraceClock clock = trace::trace_clock();
    const i64 after = IntervalTime::now().count_nanoseconds();
    check(clock.begin_nanoseconds >= before && clock.now_nanoseconds <= after && clock.now_ticks > clock.begin_ticks,
          "the clock spans the trace");
    std::printf(failures == 0 ? "ok: %llu events read, %llu readings past the first\n" : "failed: %llu, %llu\n",
                static_cast<unsigned long long>(given), static_cast<unsigned long long>(wrapped));
    return failures == 0 ? 0 : 1;
}
