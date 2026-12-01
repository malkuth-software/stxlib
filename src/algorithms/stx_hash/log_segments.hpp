#pragma once

// stx_hash::LogSegments: an array that grows without ever moving an
// element, on the two-level rule of linear_table.hpp. Element i lives in a
// segment picked by floor(log2(i)): segment 0 holds elements 0 .. 2^F - 1,
// and segment s >= 1 holds 2^(F+s-1) .. 2^(F+s) - 1. The table of segments
// is fixed, an element is reached by arithmetic, and making room for one
// more element is at most one allocation of an untouched block.
//
// Elements are trivially copyable records written before they are read;
// the array neither constructs nor destroys them.

#include "stxlib/types.hpp"

#include <bit>
#include <type_traits>

namespace stxlib::stx_hash {

template <typename Element, u32 FirstLevel, typename Blocks>
class LogSegments final {
public:
    static_assert(std::is_trivially_copyable_v<Element>, "elements are plain records");

    // Indexes below 2^32.
    static constexpr u32 segment_slots = 32 - FirstLevel + 1;

    LogSegments() noexcept = default;
    explicit LogSegments(const Blocks& blocks) noexcept : blocks_(blocks) {}
    LogSegments(const LogSegments&) = delete;
    LogSegments& operator=(const LogSegments&) = delete;
    // Held in place by a core, which is never moved.
    LogSegments(LogSegments&&) = delete;
    LogSegments& operator=(LogSegments&&) = delete;
    ~LogSegments() { release(); }

    // Makes element `index` reachable. False when its segment cannot be had.
    [[nodiscard]] bool reach(const u32 index) noexcept {
        const u32 segment = segment_of(index);
        if (segments_[segment] != nullptr) return true;
        const u32 level = segment == 0 ? FirstLevel : FirstLevel + segment - 1;
        const usize most = ~usize{0} / sizeof(Element);
        if ((most >> level) == 0) return false;
        void* const block = blocks_.allocate((usize{1} << level) * sizeof(Element), alignof(Element));
        if (block == nullptr) return false;
        segments_[segment] = static_cast<Element*>(block);
        return true;
    }

    // Element `index`, which reach(index) made reachable.
    [[nodiscard]] Element& at(const u32 index) const noexcept {
        const u32 first = u32{1} << FirstLevel;
        if (index < first) return segments_[0][index];
        const u32 top = static_cast<u32>(std::bit_width(index)) - 1;
        return segments_[top - FirstLevel + 1][index - (u32{1} << top)];
    }

    void release() noexcept {
        for (u32 slot = 0; slot < segment_slots; ++slot) {
            if (segments_[slot] != nullptr) blocks_.release(segments_[slot]);
            segments_[slot] = nullptr;
        }
    }

private:
    [[nodiscard]] static u32 segment_of(const u32 index) noexcept {
        const u32 first = u32{1} << FirstLevel;
        if (index < first) return 0;
        const u32 top = static_cast<u32>(std::bit_width(index)) - 1;
        return top - FirstLevel + 1;
    }

    Element* segments_[segment_slots]{};
    [[no_unique_address]] Blocks blocks_{};
};

} // namespace stxlib::stx_hash
