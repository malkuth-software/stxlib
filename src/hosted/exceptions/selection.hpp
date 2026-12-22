#pragma once

// Whether this build's exceptions run on STXlib's own runtime (this
// directory). The one place that decides, read by the C++ and the assembly.
//
// Windows: the compiler's target says so. <arch>-stx-windows-msvc emits
// ordinary landing pads and __stx_throw; <arch>-pc-windows-msvc emits
// funclets, which the older runtime serves (../windows/msvc_runtime,
// frame_handler.cpp and the files its README lists under "To delete").
// Elsewhere: the toolchain links the C++ runtime from static archives, so
// this runtime's symbols can stand in for libc++abi's exception members and
// libunwind (CMakeLists.txt passes STXLIB_STATIC_CXX_RUNTIME, from the
// toolchain file's GUI_FORMS_STATIC_CXX_RUNTIME). Neither is an option of
// this repository.

#if defined(_WIN32)
#if defined(__is_target_vendor)
#if __is_target_vendor(stx)
#define STXLIB_OWN_EXCEPTIONS 1
#endif
#endif
#elif defined(STXLIB_STATIC_CXX_RUNTIME)
#define STXLIB_OWN_EXCEPTIONS 1
#endif
