#pragma once

// Arms the test build's fault plan (src/state/state.hpp, FaultPlan) for one
// scope: at `site`, the next `passes` host calls go through and the next
// `refusals` are refused; the destructor turns the site off again. Built
// only with STXLIB_FAULT_INJECTION (CMakeLists.txt, on with the tests); a
// test without it reports its fault cases as not built, never as passed.
// A test that includes this header needs src/ on its include path and
// STXLIB_SHADOW as stxlib_state has it (CMakeLists.txt, the fault tests).

#include "state/state.hpp"

namespace stxlib_tests {

#if defined(STXLIB_FAULT_INJECTION)
inline constexpr bool fault_plan_built = true;

class FaultScope final {
public:
    FaultScope(const stxlib::state::FaultSite site, const stxlib::u32 passes, const stxlib::u32 refusals) noexcept
        : site_(static_cast<stxlib::usize>(site)),
          before_(stxlib::state::current_process().faults.refused[site_].load(std::memory_order_acquire)) {
        stxlib::state::FaultPlan& plan = stxlib::state::current_process().faults;
        plan.refusals[site_].store(0, std::memory_order_release);
        plan.passes[site_].store(passes, std::memory_order_release);
        plan.refusals[site_].store(refusals, std::memory_order_release);
    }
    ~FaultScope() { off(); }
    FaultScope(const FaultScope&) = delete;
    FaultScope& operator=(const FaultScope&) = delete;

    // Turns the site off; idempotent.
    void off() noexcept {
        stxlib::state::FaultPlan& plan = stxlib::state::current_process().faults;
        plan.refusals[site_].store(0, std::memory_order_release);
        plan.passes[site_].store(0, std::memory_order_release);
    }
    // The refusals made at the site since this scope armed it.
    [[nodiscard]] stxlib::u64 refused() const noexcept {
        const stxlib::u64 now = stxlib::state::current_process().faults.refused[site_].load(std::memory_order_acquire);
        return now - before_;
    }

private:
    stxlib::usize site_;
    stxlib::u64 before_;
};
#else
inline constexpr bool fault_plan_built = false;
#endif

} // namespace stxlib_tests
