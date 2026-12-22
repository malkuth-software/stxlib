#pragma once

// The modules whose functions can be traced, and switching them on
// (modules.cpp, in stxlib_state). Tracing is switched on once, normally at
// launch; functions already running then are not in the trace.

#include "stxlib/types.hpp"

namespace stxlib::trace {

struct ModuleEntry final {
    u32* word;
    ModuleEntry* next;
};

void join_modules(ModuleEntry& entry) noexcept;
void leave_modules(ModuleEntry& entry) noexcept;

// Supplies the trace's memory and sets every module's word, now and as
// modules load. False when the memory cannot be had or tracing is already
// on; nothing has changed then. call_limit 0: never mute.
[[nodiscard]] bool begin_trace(u32 call_limit) noexcept;

// Starts the next frame: each function's calls are counted from nought.
void begin_trace_frame() noexcept;

} // namespace stxlib::trace
