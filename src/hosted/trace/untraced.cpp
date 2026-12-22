// Function tracing in a build whose compiler does not trace
// (include/stxlib/tracing.hpp): it never starts.

#include "stxlib/tracing.hpp"

namespace stxlib::trace {

bool begin_trace(const u32 call_limit) noexcept {
    static_cast<void>(call_limit);
    return false;
}

void begin_trace_frame() noexcept {}

u64 trace_events_recorded() noexcept {
    return 0;
}

} // namespace stxlib::trace
