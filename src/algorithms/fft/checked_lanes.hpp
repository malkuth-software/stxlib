#pragma once

// The checked-lane build (STXC C2; STXC-CPP-8, every index within its
// extent, by exhaustive checked execution).
//
// With STXLIB_FFT_CHECKED_LANES=1 (CMake option of the same name; a test
// configuration, never a library a consumer links) every load and store of
// the lane helpers (lanes.inc: v2_ld/st, v4f_ld/st, v4d_ld/st, v4d_ld2_dup;
// walk_lanes.inc: every policy's ld, st, ld2, ld2s, stl, st_lo and st_hi,
// which walk_get, walk_get2, walk_put, walk_putl, walk_put_lo/hi and the
// generated kernels all reach) checks the bytes it touches against the
// extents the plan set up for the transform: the input, the output, the
// workspace and each of the plan's blocks (tables, staging, the plan's own
// work), registered by plan.cpp at each transform's entry. An access must
// lie wholly inside one extent; anything else fails fast naming the bytes.
// In the checked build each plan block is followed by unregistered guard
// bytes, so running off one block into the next is caught too.
//
// Without the switch check_lane_extent is an empty inline function and the
// registration is compiled out: the release build carries no instruction
// of it (the release objects are unchanged).
//
// The run that uses it is tests/fft_checked_lanes_tests.cpp; the argument
// that its cap covers every size is in proofs/REPORT.md ("stx_fft lane
// extents").

#include "stxlib/error.hpp"
#include "stxlib/fail_fast.hpp"
#include "stxlib/types.hpp"

#include <bit>
#include <cstdint>

#if defined(STXLIB_FFT_CHECKED_LANES) && STXLIB_FFT_CHECKED_LANES
#define STXLIB_FFT_CHECKED_LANES_ON 1
#else
#define STXLIB_FFT_CHECKED_LANES_ON 0
#endif

namespace stxlib::fft::detail {

inline constexpr bool checked_lanes = STXLIB_FFT_CHECKED_LANES_ON != 0;

// The unregistered bytes after each plan block in the checked build.
inline constexpr usize checked_guard_bytes = 64;

// The extents one thread's transform may touch: at most the plan's blocks
// (plan_block_capacity, plan_state.hpp, which asserts the room), input,
// output and workspace, and a kernel's local arrays (at most eight live).
inline constexpr usize checked_extent_capacity = 64;

struct CheckedExtent final {
    std::uintptr_t begin{0};
    std::uintptr_t end{0};
};

struct CheckedExtents final {
    CheckedExtent extents[checked_extent_capacity]{};
    usize count{0};
    // Lane accesses checked since the thread started (the run reads it to
    // see that its transforms were checked at all).
    u64 checks{0};
};
static_assert(__is_trivially_destructible(CheckedExtents), "a thread_local record (tools/check_globals.py)");

// The calling thread's extents. Checked builds only: a thread_local,
// trivially destructible record, outside stxlib_state because it exists only
// in a test configuration (AGENTS.md's state rule binds the library a
// consumer links; this record is never in one).
[[nodiscard]] inline CheckedExtents& checked_extents() noexcept {
    thread_local CheckedExtents extents{};
    return extents;
}

[[noreturn]] inline void lane_outside_extents() noexcept {
    fail_fast(ErrorRecord::make(ErrorKind::internal_failure, "stxlib.fft.checked_lanes",
                                ErrorDetail{.message = "a lane access outside every extent the plan set up"}));
}

// Whether [p, p + bytes) lies inside one registered extent; fails fast if
// not. With no extent registered (a kernel called below the public calls,
// as the benchmark does) nothing is checked.
inline void check_lane_extent(const void* const p, const usize bytes) noexcept {
    if constexpr (checked_lanes) {
        CheckedExtents& record = checked_extents();
        if (record.count == 0) return;
        const std::uintptr_t begin = std::bit_cast<std::uintptr_t>(p);
        const std::uintptr_t end = begin + bytes;
        for (usize index = 0; index < record.count; ++index) {
            const CheckedExtent& extent = record.extents[index];
            if (begin >= extent.begin && end <= extent.end && end >= begin) {
                record.checks = record.checks + 1;
                return;
            }
        }
        lane_outside_extents();
    }
}

// Registers extents and drops them on every exit. In a release build every
// member is empty (if constexpr), so a scope compiles to nothing.
class CheckedExtentScope final {
public:
    CheckedExtentScope() noexcept : saved_(checked_lanes ? checked_extents().count : 0) {}
    ~CheckedExtentScope() {
        if constexpr (checked_lanes) checked_extents().count = saved_;
    }
    CheckedExtentScope(const CheckedExtentScope&) = delete;
    CheckedExtentScope& operator=(const CheckedExtentScope&) = delete;

    void add(const void* const p, const usize bytes) noexcept {
        if constexpr (checked_lanes) {
            if (p == nullptr || bytes == 0) return;
            CheckedExtents& record = checked_extents();
            if (record.count == checked_extent_capacity) lane_outside_extents();
            const std::uintptr_t begin = std::bit_cast<std::uintptr_t>(p);
            record.extents[record.count] = CheckedExtent{.begin = begin, .end = begin + bytes};
            record.count = record.count + 1;
        }
    }

private:
    usize saved_{0};
};

// A kernel's local array that lane helpers store into or load from (the
// generated kernels' a, c, dc and ny; DIT's float32 terminal temporaries):
// an extent for as long as the array's block lasts.
class CheckedLocalExtent final {
public:
    template <typename Element, usize Count>
    explicit CheckedLocalExtent(Element (&array)[Count]) noexcept {
        scope_.add(static_cast<const void*>(array), Count * sizeof(Element));
    }
    CheckedLocalExtent(const CheckedLocalExtent&) = delete;
    CheckedLocalExtent& operator=(const CheckedLocalExtent&) = delete;

private:
    CheckedExtentScope scope_;
};

} // namespace stxlib::fft::detail
