// The sequence trees' revision source (sequence_tree.hpp, "Execution"):
// ProcessState::sequence_revision_source in stxlib_state, so every module
// that links STXlib shares one counter (AGENTS.md, hard boundaries; btree
// audit finding W5). Compiled into stxlib_algorithms, which carries the
// state's build-type key (STXLIB_SHADOW), not into each includer.

#include "algorithms/stx_btree/sequence_tree.hpp"

#include "state/state.hpp"

#include <atomic>
#include <cstdint>

namespace stxlib::stx_btree::detail {

// Relaxed: a revision only has to be unique, and each tree is used by one
// thread.
std::uint64_t next_sequence_revision() noexcept {
    const std::uint64_t result = static_cast<std::uint64_t>(
        state::current_process().sequence_revision_source.fetch_add(1, std::memory_order_relaxed));
    return result;
}

} // namespace stxlib::stx_btree::detail
