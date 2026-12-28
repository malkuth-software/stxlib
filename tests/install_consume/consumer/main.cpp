// The consumer of the install-and-consume check: a vector, a hash and an
// atomic read-modify-write (an outline-atomics helper call on aarch64); and
// the installed stxlib_state's layout key, which must not carry the test
// build's fault plan (bit 30; src/state/state.hpp, layout_fault_plan).
#include "stxlib/vector.hpp"

#include <atomic>
#include <cstdio>

// stxlib_state's own accessor (src/state/state.hpp), declared here because
// the installed headers do not name it: it answers its state for the one key
// it was built with and null for every other.
namespace stxlib::state {
struct ProcessState;
ProcessState* process_state(unsigned int expected_layout) noexcept;
} // namespace stxlib::state

namespace {

constexpr unsigned int fault_plan_bit = 1U << 30;
constexpr unsigned int shadow_bit = 1U << 31;

// The installed state's key, found by asking every version with each build
// bit; 0 when no key or more than one is accepted.
unsigned int installed_layout_key() {
    unsigned int found = 0;
    int accepted = 0;
    for (unsigned int version = 1; version < 1024; ++version) {
        const unsigned int keys[4] = {version, version | shadow_bit, version | fault_plan_bit,
                                      version | shadow_bit | fault_plan_bit};
        for (const unsigned int key : keys) {
            if (stxlib::state::process_state(key) == nullptr) continue;
            found = key;
            accepted += 1;
        }
    }
    const unsigned int result = accepted == 1 ? found : 0;
    return result;
}

} // namespace

int main() {
    const unsigned int key = installed_layout_key();
    if (key == 0) {
        std::printf("stxlib consumer: the installed state accepts no single layout key\n");
        return 1;
    }
    if ((key & fault_plan_bit) != 0) {
        std::printf("stxlib consumer: the installed state carries the test build's fault plan (key %#x)\n", key);
        return 1;
    }
    stxlib::Vector<int> values;
    for (int index = 0; index < 100; ++index) {
        if (values.push_copy(index).failed()) return 1;
    }
    std::atomic<int> counter{0};
    for (const int value : values) counter.fetch_add(value, std::memory_order_relaxed);
    std::printf("stxlib consumer: %d values, sum %d\n", static_cast<int>(values.count()), counter.load());
    return counter.load() == 4950 ? 0 : 1;
}
