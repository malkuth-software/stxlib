# Toolchain for building libc++ 23.1.7 for x86_64-pc-windows-msvc (default)
# or aarch64-pc-windows-msvc (STXLIB_LIBCXX_TARGET) against
# STXlib's own C headers (src/hosted/windows/crt/include) and Windows API
# headers (src/hosted/windows/api/include), with no Windows SDK, Visual C++
# or MinGW header or library. Used by build_libcxx.sh beside this file.
#
# Inputs (cache variables, set by the script):
#   STXLIB_CRT_INCLUDE   the C headers
#   STXLIB_API_INCLUDE   the Windows API headers
#   STXLIB_LIBCXX_TARGET the triple (optional; x86_64-pc-windows-msvc)
# Optional: _stx_clang, _stx_clangxx and _stx_lld_link name the tools (cache
# values; otherwise clang and clang++ from PATH and lld-link as below), and
# the STXLIB_LLD_LINK environment variable names lld-link.
#
# Nothing is linked during configuration (CMAKE_TRY_COMPILE_TARGET_TYPE):
# without the startup objects and import libraries no executable can link
# here, and libc++ is a static library.

set(STXLIB_LIBCXX_TARGET "x86_64-pc-windows-msvc" CACHE STRING "The Windows triple libc++ is built for")
if(STXLIB_LIBCXX_TARGET MATCHES "^x86_64-(pc|stx)-windows-msvc$")
    set(CMAKE_SYSTEM_PROCESSOR "AMD64")
elseif(STXLIB_LIBCXX_TARGET MATCHES "^aarch64-(pc|stx)-windows-msvc$")
    # CMake keeps a toolchain's processor only with a system name
    # (CMakeDetermineSystem.cmake); nothing is run while libc++ is built, so
    # the cross-compiling mark this sets costs nothing.
    set(CMAKE_SYSTEM_NAME Windows)
    set(CMAKE_SYSTEM_PROCESSOR "ARM64")
else()
    message(FATAL_ERROR "libc++ is built here for <x86_64|aarch64>-<pc|stx>-windows-msvc, not ${STXLIB_LIBCXX_TARGET}")
endif()

find_program(_stx_clang NAMES clang REQUIRED)
find_program(_stx_clangxx NAMES clang++ REQUIRED)
get_filename_component(_stx_llvm_bin "${_stx_clang}" DIRECTORY)
find_program(_stx_llvm_ar NAMES llvm-ar HINTS "${_stx_llvm_bin}" NO_DEFAULT_PATH REQUIRED)
find_program(_stx_llvm_ranlib NAMES llvm-ranlib HINTS "${_stx_llvm_bin}" NO_DEFAULT_PATH REQUIRED)
# lld-link, in this order: a preset cache value (-D_stx_lld_link=<path>, or a
# wrapper toolchain file's cache entry, as GUI.Forms' tools/own_runtime.py
# writes on a cross build); the STXLIB_LLD_LINK environment variable; clang's
# own bin directory (MSYS2 CLANG64, LLVM's own packages); Homebrew's lld@23
# keg beside llvm@23, where Homebrew keeps lld since it split it out of llvm
# (LLVM 22); then PATH. Nothing is linked while libc++ is configured or
# built (a static library), but CMake records the linker.
if(NOT _stx_lld_link AND DEFINED ENV{STXLIB_LLD_LINK})
    file(TO_CMAKE_PATH "$ENV{STXLIB_LLD_LINK}" _stx_lld_link_given)
    if(NOT EXISTS "${_stx_lld_link_given}")
        message(FATAL_ERROR "STXLIB_LLD_LINK is ${_stx_lld_link_given}, which does not exist")
    endif()
    set(_stx_lld_link "${_stx_lld_link_given}" CACHE FILEPATH "LLVM COFF linker" FORCE)
endif()
file(REAL_PATH "${_stx_clang}" _stx_clang_real)
get_filename_component(_stx_llvm_bin_real "${_stx_clang_real}" DIRECTORY)
# <prefix>/opt/llvm@23/bin -> <prefix>/opt/lld@23/bin, and
# <prefix>/Cellar/llvm@23/<version>/bin -> <prefix>/opt/lld@23/bin, taken
# apart by name so opt/llvm@23's symbolic link is not followed first.
cmake_path(GET _stx_llvm_bin PARENT_PATH _stx_lld_keg)
cmake_path(GET _stx_lld_keg PARENT_PATH _stx_lld_keg)
set(_stx_lld_hints "${_stx_llvm_bin}" "${_stx_llvm_bin_real}" "${_stx_lld_keg}/lld@23/bin")
set(_stx_lld_keg "${_stx_llvm_bin_real}")
foreach(_stx_level RANGE 1 4)
    cmake_path(GET _stx_lld_keg PARENT_PATH _stx_lld_keg)
endforeach()
list(APPEND _stx_lld_hints "${_stx_lld_keg}/opt/lld@23/bin")
find_program(_stx_lld_link NAMES lld-link HINTS ${_stx_lld_hints} NO_DEFAULT_PATH)
find_program(_stx_lld_link NAMES lld-link)
if(NOT _stx_lld_link)
    message(FATAL_ERROR "No lld-link from LLVM 23 beside ${_stx_clang}, in Homebrew's lld@23 or on PATH. "
                        "Install lld 23 (Homebrew: lld@23; MSYS2: the CLANG64 lld package), or name it with "
                        "-D_stx_lld_link=<path> or the STXLIB_LLD_LINK environment variable.")
endif()

set(CMAKE_C_COMPILER "${_stx_clang}" CACHE FILEPATH "LLVM C driver")
set(CMAKE_CXX_COMPILER "${_stx_clangxx}" CACHE FILEPATH "LLVM C++ driver")
set(CMAKE_C_COMPILER_TARGET "${STXLIB_LIBCXX_TARGET}")
set(CMAKE_CXX_COMPILER_TARGET "${STXLIB_LIBCXX_TARGET}")
set(CMAKE_ASM_COMPILER_TARGET "${STXLIB_LIBCXX_TARGET}")
set(CMAKE_AR "${_stx_llvm_ar}" CACHE FILEPATH "LLVM archiver")
set(CMAKE_RANLIB "${_stx_llvm_ranlib}" CACHE FILEPATH "LLVM archive indexer")
set(CMAKE_LINKER "${_stx_lld_link}" CACHE FILEPATH "LLVM COFF linker")
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
# No runtime-library selection: CMake would otherwise pass -fms-runtime-lib,
# which defines _DLL and _MT and embeds a default-library directive for
# Microsoft's msvcrt.lib in every object. Our headers need neither macro.
set(CMAKE_MSVC_RUNTIME_LIBRARY "")
# The configuration checks re-read this file in their own projects.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES STXLIB_CRT_INCLUDE STXLIB_API_INCLUDE)

if(NOT STXLIB_CRT_INCLUDE OR NOT STXLIB_API_INCLUDE)
    message(FATAL_ERROR "set STXLIB_CRT_INCLUDE and STXLIB_API_INCLUDE")
endif()
execute_process(COMMAND "${_stx_clang}" -print-resource-dir OUTPUT_VARIABLE _stx_resource OUTPUT_STRIP_TRAILING_WHITESPACE)
file(TO_CMAKE_PATH "${_stx_resource}/include" _stx_resource_include)

# Header order: clang's resource headers, then the C headers, then the API
# headers. libc++'s own build puts its headers first (-nostdinc++ and its
# generated include folder).
# api_gaps.h: Windows API names libc++ needs that the API headers lack yet.
set(_stx_flags "-nostdinc -isystem \"${_stx_resource_include}\" -isystem \"${STXLIB_CRT_INCLUDE}\" -isystem \"${STXLIB_API_INCLUDE}\" -include \"${CMAKE_CURRENT_LIST_DIR}/api_gaps.h\" -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00")
if(STXLIB_LIBCXX_TARGET MATCHES "-stx-")
    # Every function needs an unwind record (cmake/windows-msvc-own.cmake).
    string(APPEND _stx_flags " -fasynchronous-unwind-tables")
endif()
set(CMAKE_C_FLAGS_INIT "${_stx_flags}")
set(CMAKE_CXX_FLAGS_INIT "${_stx_flags}")

# libc++'s standard, spelled for clang++ (flags.cmake): rewritten and checked
# once, at the end of the top directory, after libc++ has added its options.
include("${CMAKE_CURRENT_LIST_DIR}/flags.cmake")
get_property(_stx_flags_deferred GLOBAL PROPERTY _STX_LIBCXX_FLAGS_DEFERRED)
if(NOT _stx_flags_deferred)
    set_property(GLOBAL PROPERTY _STX_LIBCXX_FLAGS_DEFERRED ON)
    cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL stx_libcxx_flags_at_end)
endif()
