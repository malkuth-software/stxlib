// The lifetime gate's own check (roadmap item 12; stxlib/types.hpp,
// STXLIB_LIFETIMEBOUND and STXLIB_VIEW). ctest compiles this file with the
// gate's flags (CMakeLists.txt, stxlib_lifetime_gate and the
// stxlib_lifetime_gate_refuses_* cases): as it is, it must compile, which
// proves a view passed through an annotated parameter is followed to what
// it borrows (a temporary view of live storage is sound); with one
// STXLIB_LIFETIME_MISUSE_* defined it must not, which proves -Wdangling is
// an error and the marks reach it (a gate that passed with the analysis
// off would pass anything).

#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

namespace {

struct Buffer final {
    char bytes[4] = {'a', 'b', 'c', 'd'};
};

// A borrow of an argument: the result points into `buffer`.
[[nodiscard]] stxlib::View<char> bytes_of(const Buffer& buffer STXLIB_LIFETIMEBOUND) noexcept {
    const stxlib::View<char> view(buffer.bytes, 4U);
    return view;
}

// A view in, the same borrow out.
[[nodiscard]] stxlib::View<char> first_two(const stxlib::View<char> view STXLIB_LIFETIMEBOUND) noexcept {
    const stxlib::View<char> result(view.data(), 2U);
    return result;
}

[[nodiscard]] const char& first_byte(const Buffer& buffer STXLIB_LIFETIMEBOUND) noexcept {
    return buffer.bytes[0];
}

} // namespace

int main() {
    const Buffer buffer{};
    // Sound: every view borrows `buffer`, which outlives them; the
    // temporary views in between own nothing (STXLIB_VIEW).
    const stxlib::View<char> whole = bytes_of(buffer);
    const stxlib::View<char> part = first_two(bytes_of(buffer));
    const stxlib::View<char> again = first_two(stxlib::View<char>(buffer.bytes, 4U));
    int total = static_cast<int>(whole.count() + part.count() + again.count());
#if defined(STXLIB_LIFETIME_MISUSE_REFERENCE)
    // A reference into a temporary argument, kept.
    const char& kept = first_byte(Buffer{});
    total = total + kept;
#endif
#if defined(STXLIB_LIFETIME_MISUSE_VIEW)
    // A view of a temporary argument, kept.
    const stxlib::View<char> kept = bytes_of(Buffer{});
    total = total + static_cast<int>(kept.count());
#endif
#if defined(STXLIB_LIFETIME_MISUSE_THROUGH)
    // The same, through a second annotated call: the analysis follows the
    // temporary view to the temporary buffer it borrows.
    const stxlib::View<char> kept = first_two(bytes_of(Buffer{}));
    total = total + static_cast<int>(kept.count());
#endif
    return total == 10 ? 0 : 1;
}
