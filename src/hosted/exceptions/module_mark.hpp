#pragma once

// The mark that tells our images from others on Windows. The startup library
// puts one in every image linked with our toolchain (src/hosted/
// windows_msvc_startup/sections.cpp), in its own section: how that image
// names our personality, the runtime it reaches (its own static copy, or a
// shared one), and its own C library's terminate, which holds the handler
// that image's code set. The magic number changes with the layout of the
// runtime's records, so an image built with another layout is foreign. No
// headers of the C++ library, which the startup library is built before.

namespace stxlib::exceptions {

inline constexpr char module_mark_section[8] = {'.', 's', 't', 'x', 'm', 'o', 'd', '\0'};
inline constexpr unsigned long long module_mark_magic = 0x31444f4d58545300ull; // "\0STXMOD1"

struct ModuleMark final {
    unsigned long long magic;
    int (*personality)(void*, void*, void*, void*);
    const void* (*runtime)();
    void (*terminate)();
};

} // namespace stxlib::exceptions

extern "C" {
// The language handler clang names in every function with a landing pad.
int __stx_personality_v1(void* record, void* frame, void* context, void* dispatcher) noexcept;
// The runtime this image reaches (runtime.hpp, ProcessRuntime).
const void* stxlib_exception_runtime_identity() noexcept;
}
