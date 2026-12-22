#pragma once

// The modules whose functions can be traced, and switching them on
// (modules.cpp, in stxlib_state). Tracing is switched on once, normally at
// launch; functions already running then are not in the trace.

#include "state/state.hpp"
#include "stxlib/tracing.hpp"
#include "stxlib/types.hpp"

namespace stxlib::trace {

struct ModuleEntry final {
    u32* word;
    ModuleEntry* next;
};

STXLIB_STATE_API void join_modules(ModuleEntry& entry) noexcept;
STXLIB_STATE_API void leave_modules(ModuleEntry& entry) noexcept;

} // namespace stxlib::trace
