#pragma once

// The count of the growable blocks' address space (state.hpp, SpaceUsage),
// kept by stxlib_state for every module: both allocator backends' space
// calls (stx_minmallocpp/state_calls.cpp, allocator.cpp) note what they
// reserve, commit, decommit and release here. Relaxed atomics: the count is
// a report, read whole only when nothing changes it (a test, a census).

#include "state/state.hpp"

namespace stxlib::state::space_usage {

void reserved(usize bytes) noexcept;
void extended(usize bytes) noexcept;
void committed(usize bytes) noexcept;
void decommitted(usize bytes) noexcept;
void released(usize bytes, usize committed_bytes) noexcept;
[[nodiscard]] SpaceUsage now() noexcept;

} // namespace stxlib::state::space_usage
