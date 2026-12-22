// stxlib/tracing.hpp over the program's one trace (hosted/trace/modules.hpp).

#include "stxlib/tracing.hpp"

#include "hosted/trace/modules.hpp"
#include "stxlib/clocks.hpp"

namespace stxlib::trace {

bool begin_trace_t::operator()(const u32 call_limit) const noexcept {
    const bool started = start_trace(call_limit, IntervalTime::now().count_nanoseconds());
    return started;
}

void begin_trace_frame_t::operator()() const noexcept {
    next_trace_frame();
}

u64 trace_events_recorded_t::operator()() const noexcept {
    const u64 recorded = count_trace_events();
    return recorded;
}

TraceThreadReading read_trace_thread_t::operator()(const usize place, const MutableView<TraceEvent> room) const noexcept {
    const TraceThreadReading reading = read_thread(place, room);
    return reading;
}

usize read_trace_counts_t::operator()(const usize place, const MutableView<TraceCount> room) const noexcept {
    const usize given = read_counts(place, room);
    return given;
}

TraceClock trace_clock_t::operator()() const noexcept {
    const TraceClock clock = read_clock(IntervalTime::now().count_nanoseconds());
    return clock;
}

} // namespace stxlib::trace
