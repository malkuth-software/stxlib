// Function tracing in a build whose compiler does not trace
// (modules.hpp): it never starts.

#include "hosted/trace/modules.hpp"
#include "hosted/trace/wait.hpp"

namespace stxlib::trace {

bool start_trace(const u32 call_limit, const i64 now_nanoseconds) noexcept {
    static_cast<void>(now_nanoseconds);
    static_cast<void>(call_limit);
    return false;
}

void next_trace_frame() noexcept {}

void note_wait_begins() noexcept {}

void note_wait_ends() noexcept {}

u64 count_trace_events() noexcept {
    return 0;
}

TraceThreadReading read_thread(const usize place, const MutableView<TraceEvent> room) noexcept {
    static_cast<void>(place);
    static_cast<void>(room);
    return TraceThreadReading{};
}

usize read_counts(const usize place, const MutableView<TraceCount> room) noexcept {
    static_cast<void>(place);
    static_cast<void>(room);
    return 0;
}

TraceClock read_clock(const i64 now_nanoseconds) noexcept {
    static_cast<void>(now_nanoseconds);
    return TraceClock{};
}

} // namespace stxlib::trace
