#pragma once

// The parts of Windows' unwind records that both finding a frame
// (frames_windows.cpp) and leaving it (step_windows_<arch>.cpp) read.

#include "hosted/exceptions/reading.hpp"
#include "hosted/exceptions/runtime.hpp"

namespace stxlib::exceptions {

#if defined(_M_ARM64)

struct Arm64Record final {
    u32 length;          // of the function, in instructions
    bool has_handler;    // its address follows the codes
    const Byte* codes;
    usize code_bytes;
};

[[nodiscard]] Arm64Record read_arm64_record(const Byte* record) noexcept;

#else

// RUNTIME_FUNCTION: start, end, and UNWIND_INFO, each an image offset.
inline constexpr usize x64_entry_bytes = 12;
// UNWIND_INFO's flags, above the three version bits.
inline constexpr u32 x64_exception_handler = 1;
inline constexpr u32 x64_unwind_handler = 2;
inline constexpr u32 x64_chained = 4;

// Past the codes: the handler's offset, or the chained entry itself.
[[nodiscard]] inline const Byte* after_x64_codes(const Byte* const information) noexcept {
    const usize count = information[2];
    return information + 4 + (count + 1) / 2 * 4; // an even number of two-byte codes
}
[[nodiscard]] inline bool is_chained(const Byte* const information) noexcept {
    return ((static_cast<u32>(information[0]) >> 3) & x64_chained) != 0;
}
[[nodiscard]] inline const Byte* chained_entry(const Byte* const information) noexcept {
    return after_x64_codes(information);
}

#endif

} // namespace stxlib::exceptions
