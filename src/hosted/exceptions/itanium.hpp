#pragma once

// What the ELF and Mach-O sides share: the personality, and DWARF frames.

#include "hosted/exceptions/runtime.hpp"

namespace stxlib::exceptions {

// Whether a function with this personality has a catch table of the
// Itanium form that we act on: ours, and on Apple also Objective-C++'s.
[[nodiscard]] bool reads_catch_table(uptr personality) noexcept;

// --- .eh_frame (dwarf_frames.cpp) ------------------------------------------------

// Reads the frame description at `record`; false when it does not cover
// `address` or has a form no compiler of ours writes.
[[nodiscard]] bool read_dwarf_frame(const Byte* record, uptr address, Frame& frame) noexcept;
[[nodiscard]] bool step_dwarf_frame(const Frame& frame, Context& context) noexcept;

} // namespace stxlib::exceptions

extern "C" STXLIB_EXCEPTION_API int __gxx_personality_v0(int version, int actions, stxlib::u64 exception_class,
                                                         stxlib::exceptions::Header* header, void* context);
#if defined(__APPLE__)
extern "C" STXLIB_EXCEPTION_API int __objc_personality_v0(int version, int actions, stxlib::u64 exception_class,
                                                         stxlib::exceptions::Header* header, void* context);

namespace stxlib::exceptions {

using Personality = decltype(&__gxx_personality_v0);

// The system's own __objc_personality_v0 (frames_macos.cpp); null in a
// process without Objective-C.
[[nodiscard]] Personality find_systems_objective_c() noexcept;

} // namespace stxlib::exceptions
#endif
