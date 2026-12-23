#pragma once

#include "stxlib/types.hpp"

namespace stxlib::exceptions {

#if defined(__aarch64__) || defined(_M_ARM64)

// A saved return address without its pointer-authentication signature, which
// lies in the bits an address does not use. xpaclri, in the hint space: a
// processor without the feature does nothing, and an unsigned address is
// unchanged. It works on x30 only.
[[nodiscard]] inline u64 without_signature(const u64 address) noexcept {
    register u64 link __asm__("x30") = address;
    __asm__("hint #7" : "+r"(link));
    return link;
}

#endif

} // namespace stxlib::exceptions
