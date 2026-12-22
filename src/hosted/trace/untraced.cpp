// Function tracing in a build whose compiler does not trace
// (modules.hpp): it never starts.

#include "hosted/trace/modules.hpp"

namespace stxlib::trace {

bool start_trace(const u32 call_limit) noexcept {
    static_cast<void>(call_limit);
    return false;
}

void next_trace_frame() noexcept {}

u64 count_trace_events() noexcept {
    return 0;
}

} // namespace stxlib::trace
