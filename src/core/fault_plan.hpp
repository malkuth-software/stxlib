#pragma once

// The boundary's call sites for the test build's fault plan
// (state/state.hpp, FaultPlan; CMakeLists.txt, STXLIB_FAULT_INJECTION).
// Each wraps one host call: the plan may refuse it first, as the host
// would, and otherwise the host is asked. Without STXLIB_FAULT_INJECTION
// each is the host call alone, so a release build is unchanged. The same
// call sites on every host, so a refusal takes the same path everywhere.

#include "hosted/managed_thread_backend.hpp"
#include "state/state.hpp"
#include "stxlib/types.hpp"

namespace stxlib::faults {

// managed_backend::commit for a ManagedThread slot's pages or its arena,
// unless the plan refuses this page commit (FaultSite::page_commit).
[[nodiscard]] inline bool commit_pages(void* const address, const u64 bytes) noexcept {
#if defined(STXLIB_FAULT_INJECTION)
    if (state::fault_refused(state::FaultSite::page_commit)) return false;
#endif
    const bool committed = managed_backend::commit(address, bytes);
    return committed;
}

} // namespace stxlib::faults
