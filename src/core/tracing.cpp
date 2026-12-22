// stxlib/tracing.hpp over the program's one trace (hosted/trace/modules.hpp).

#include "stxlib/tracing.hpp"

#include "hosted/trace/modules.hpp"

namespace stxlib::trace {

bool begin_trace_t::operator()(const u32 call_limit) const noexcept {
    const bool started = start_trace(call_limit);
    return started;
}

void begin_trace_frame_t::operator()() const noexcept {
    next_trace_frame();
}

u64 trace_events_recorded_t::operator()() const noexcept {
    const u64 recorded = count_trace_events();
    return recorded;
}

} // namespace stxlib::trace
