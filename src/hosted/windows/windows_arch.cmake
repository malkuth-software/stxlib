# The Windows target architecture of an MSVC-target build of STXlib's own
# runtime: x86_64-pc-windows-msvc (x64) or aarch64-pc-windows-msvc (arm64),
# the two targets of owner 2026-12-05 (windows-arm64 study D2). Included,
# after project(), by every project that builds the runtime or links its
# import libraries: the root build (STXLIB_MSVC_RUNTIME), the own runtime
# (own_runtime), the C++ runtime and startup directories, and the
# conformance suite (tests/msvc_runtime).
#
# The triple's vendor is the compiler's too. pc is the Microsoft ABI with its
# funclets. stx is the same object ABI with STXlib's exceptions (ordinary
# landing pads, src/hosted/exceptions), which only a compiler carrying our
# patch emits; STXLIB_WINDOWS_STX_EXCEPTIONS follows from it and picks the
# runtime's sources, as src/hosted/exceptions/selection.hpp does in them.
#
# The architecture comes from the compiler, never from the host: on a
# windows-arm64 host the MSYS2 cmake is an x64 program under emulation and
# CMAKE_HOST_SYSTEM_PROCESSOR says AMD64. In order: the triple the
# GUI.Forms toolchain chose (GUI_FORMS_WINDOWS_TARGET), the compiler target
# (CMAKE_CXX_COMPILER_TARGET), CMake's architecture id for a compiler that
# simulates MSVC (CMAKE_CXX_COMPILER_ARCHITECTURE_ID, from _M_ARM64 or
# _M_X64), then CMAKE_SYSTEM_PROCESSOR.
#
# Sets:
#   STXLIB_WINDOWS_ARCH             x64 or arm64
#   STXLIB_WINDOWS_TRIPLE           the clang triple, also CMAKE_ASM_COMPILER_TARGET's value
#   STXLIB_WINDOWS_DLLTOOL_MACHINE  llvm-dlltool -m (i386:x86-64, arm64)
#   STXLIB_WINDOWS_ASM_SUFFIX       the suffix of the runtime's assembly files (x64, arm64)
#   STXLIB_WINDOWS_STX_EXCEPTIONS   ON for the stx vendor

set(stxlib_windows_arch_hint "")
foreach(stxlib_windows_arch_source IN ITEMS GUI_FORMS_WINDOWS_TARGET CMAKE_CXX_COMPILER_TARGET CMAKE_C_COMPILER_TARGET
                                            CMAKE_CXX_COMPILER_ARCHITECTURE_ID CMAKE_SYSTEM_PROCESSOR)
    if(stxlib_windows_arch_hint STREQUAL "" AND DEFINED ${stxlib_windows_arch_source}
       AND NOT "${${stxlib_windows_arch_source}}" STREQUAL "")
        set(stxlib_windows_arch_hint "${${stxlib_windows_arch_source}}")
    endif()
endforeach()
string(TOLOWER "${stxlib_windows_arch_hint}" stxlib_windows_arch_hint)
set(STXLIB_WINDOWS_STX_EXCEPTIONS OFF)
set(stxlib_windows_vendor "pc")
if(stxlib_windows_arch_hint MATCHES "-stx-windows-msvc")
    set(STXLIB_WINDOWS_STX_EXCEPTIONS ON)
    set(stxlib_windows_vendor "stx")
endif()
if(stxlib_windows_arch_hint MATCHES "^(aarch64|arm64)")
    set(STXLIB_WINDOWS_ARCH "arm64")
    set(STXLIB_WINDOWS_TRIPLE "aarch64-${stxlib_windows_vendor}-windows-msvc")
    set(STXLIB_WINDOWS_DLLTOOL_MACHINE "arm64")
elseif(stxlib_windows_arch_hint STREQUAL "" OR stxlib_windows_arch_hint MATCHES "^(x86_64|amd64|x64)")
    set(STXLIB_WINDOWS_ARCH "x64")
    set(STXLIB_WINDOWS_TRIPLE "x86_64-${stxlib_windows_vendor}-windows-msvc")
    set(STXLIB_WINDOWS_DLLTOOL_MACHINE "i386:x86-64")
else()
    message(FATAL_ERROR "STXlib's MSVC-target runtime is for x64 and arm64 Windows, not '${stxlib_windows_arch_hint}'")
endif()
set(STXLIB_WINDOWS_ASM_SUFFIX "${STXLIB_WINDOWS_ARCH}")
