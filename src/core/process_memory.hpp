// The allocation path of state the process owns (state.hpp, ProcessState):
// a block that outlives every run, whichever thread grows it.
//
// On a ManagedThread stxlib::memory serves from the run's arena unless a
// ProcessHeapScope is open (memory.cpp; managed_thread.hpp, "Memory"), and a
// kill returns that arena at once. A process member grown there would be
// left naming pages without access, so ProcessState's growable members
// (abandoned_children, console_pending) take their blocks here, which never
// asks for the calling thread's run: what the process owns comes from the
// process's allocator by construction, not by each caller remembering a
// scope. A block from here is released with memory::release as usual (it
// is not in a run's range).

#pragma once

#include "stxlib/memory.hpp"

namespace stxlib::memory {

// ic: Requires power_of_two(alignment), else returns SizedBlock{}. Fails exhausted as allocate_at_least does.
[[nodiscard]] SizedBlock process_allocate_at_least(usize size, usize alignment) noexcept;

} // namespace stxlib::memory
