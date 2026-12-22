#pragma once

// The modules whose functions can be traced, and switching them on
// (modules.cpp, in stxlib_state). Tracing is switched on once, normally at
// launch; functions already running then are not in the trace.

#include "state/api.hpp"
#include "stxlib/tracing.hpp"
#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

namespace stxlib::trace {

struct ModuleEntry final {
    u32* word;
    ModuleEntry* next;
};

STXLIB_STATE_API void join_modules(ModuleEntry& entry) noexcept;
STXLIB_STATE_API void leave_modules(ModuleEntry& entry) noexcept;

// What stxlib/tracing.hpp promises, for the program's one trace.
[[nodiscard]] STXLIB_STATE_API bool start_trace(u32 call_limit, i64 now_nanoseconds) noexcept;
STXLIB_STATE_API void next_trace_frame() noexcept;
[[nodiscard]] STXLIB_STATE_API u64 count_trace_events() noexcept;
[[nodiscard]] STXLIB_STATE_API TraceThreadReading read_thread(usize place, MutableView<TraceEvent> room) noexcept;
[[nodiscard]] STXLIB_STATE_API usize read_counts(usize place, MutableView<TraceCount> room) noexcept;
// The trace's beginning on both clocks, and the counter now.
[[nodiscard]] STXLIB_STATE_API TraceClock read_clock(i64 now_nanoseconds) noexcept;

} // namespace stxlib::trace
