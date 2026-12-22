#pragma once

// A thread's waits, in the trace beside its functions. A WaitScope stands
// around each host call in which STXlib gives up its thread until something
// happens; the time inside it is waiting, not work, of the function that
// waits. One call into stxlib_state at each end, which a wait does not
// notice; it writes nothing while no trace runs. Taking a free lock is not
// a wait and is not noted.

#include "state/api.hpp"

namespace stxlib::trace {

STXLIB_STATE_API void note_wait_begins() noexcept;
STXLIB_STATE_API void note_wait_ends() noexcept;

class [[nodiscard]] WaitScope final {
public:
    WaitScope() noexcept { note_wait_begins(); }
    ~WaitScope() { note_wait_ends(); }
    WaitScope(const WaitScope&) = delete;
    WaitScope& operator=(const WaitScope&) = delete;
};

} // namespace stxlib::trace
