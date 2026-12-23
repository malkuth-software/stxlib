# STXlib on the Windows MSVC targets, x86_64-pc-windows-msvc (windows-x64)
# and aarch64-pc-windows-msvc (windows-arm64), with STXlib's own runtime and
# nothing else (owner, 2026-11-24: no MinGW, no Visual C++ tools, no Windows
# SDK; 2026-12-07: STXlib's and stx's Windows CI build through STXlib's
# runtime). The pinned LLVM 23.1.7 clang compiles and lld-link links; every
# header and library is STXlib's:
#   - the C library and its headers (src/hosted/windows/libc,
#     src/hosted/windows/crt/include), which imports kernel32 only (ntdll
#     and bcryptprimitives entries are found at run time): no image imports
#     ucrtbase.dll or an api-ms-win-crt-* forwarder;
#   - the Windows API headers and one export list per system DLL
#     (src/hosted/windows/api/include, api/lib/<dll>.def);
#   - the startup objects (src/hosted/windows_msvc_startup) and the C++
#     runtime (src/hosted/windows/msvc_runtime), assembled with the C library
#     and the import libraries by src/hosted/windows/own_runtime;
#   - libc++ 23, static, built against those headers with
#     _LIBCPP_NO_VCRUNTIME (tools/windows_libcxx).
# tools/windows_own_runtime.py build makes the last two and prints the
# settings below. This file is GUI.Forms' cmake/llvm22-windows-msvc.cmake
# with GUI_FORMS_MSVC_RUNTIME=OWN (its llvm22-windows-msvc-own.cmake) and
# without the Visual C++ and Windows SDK mode; the variable names are that
# toolchain's, which STXlib's own_runtime, msvc_runtime and startup projects
# read. Keep the two in step.
#
#   cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=<stxlib>/cmake/windows-msvc-own.cmake
#
# Settings (cache entries, else the environment; all forwarded to try_compile):
#   GUI_FORMS_OWN_RUNTIME_SOURCE  the STXlib source holding the headers and
#                                 the export lists (required);
#   GUI_FORMS_OWN_RUNTIME_PREFIX  the build tree of src/hosted/windows/
#                                 own_runtime: its lib/ holds the startup and
#                                 runtime archives and the import libraries.
#                                 Empty is the bootstrap: the headers only, for
#                                 building that project and libc++ themselves
#                                 (nothing is linked, and try_compile builds
#                                 static libraries);
#   GUI_FORMS_LIBCXX_PREFIX       libc++'s install (headers and archives);
#                                 empty while libc++ itself is built;
#   GUI_FORMS_WINDOWS_ARCH        x64 or arm64 (default: the environment's
#                                 GUI_FORMS_WINDOWS_ARCH, HARNESS_WINDOWS_ARCH
#                                 or HARNESS_WINDOWS_NATIVE_ARCH, else x64);
#   GUI_FORMS_LINK_MAP            ON writes a link map beside every image
#                                 (lld-link /lldmap), the evidence that nothing
#                                 was read from a Microsoft or MinGW folder
#                                 (tools/windows_own_runtime.py evidence).
#
# Include order: libc++'s headers, clang's resource headers, the C library
# headers, the Windows API headers. -nostdinc drops every directory the
# driver would add (the tools', the SDK's, INCLUDE from the environment, and
# the resource directory, which is named again).
#
# Link: -nostdlib (no libcmt or oldnames default library), /NODEFAULTLIB
# (every /DEFAULTLIB directive in an object is ignored, so a library is read
# only when it is named), and every archive and import library in the
# prefix's lib/ named on each link. The driver still passes lld-link library
# directories inside the Visual C++ tools and the Windows SDK it detects,
# even with -nostdlib, so both roots are pointed at an empty directory of
# this build; only clang's own resource lib/windows directory stays on the
# search path, and no library of that name is ever asked for.

# --- the architecture -------------------------------------------------------------
# GUI_FORMS_WINDOWS_ARCH, x64 or arm64: the cache entry, else the
# environment's GUI_FORMS_WINDOWS_ARCH or HARNESS_WINDOWS_ARCH (CI sets one
# for every Windows job), else the host's native machine as the harness
# recorded it (HARNESS_WINDOWS_NATIVE_ARCH; an x64 cmake.exe on an arm64 host
# runs under emulation and cannot tell),
# else x64. Environment variables as well as the cache entry, so that
# try_compile's projects see the same target. No -march: windows-arm64 builds
# clang's armv8-a, as our other arm64 targets (owner, 2026-12-05, D3).
#
# x64 is exactly what it was: CMAKE_SYSTEM_NAME stays unset (setting it
# marks a build as cross compiling), and the host, Windows x64, runs what
# this target builds (the tests); a cross build from another host names the system in a
# wrapper (tools/windows_own_runtime.py).
# arm64 sets CMAKE_SYSTEM_PROCESSOR to ARM64, which the products branch on
# (hardening, the import-library machine, Skia's trap), and so must set
# CMAKE_SYSTEM_NAME too: CMake replaces a toolchain's processor with the
# host's (AMD64 under emulation) unless the system is named
# (CMakeDetermineSystem.cmake). On an arm64 Windows host the build is still
# native: CMAKE_CROSSCOMPILING is set FALSE, and the host runs what it
# builds.
set(_gf_windows_arch "${GUI_FORMS_WINDOWS_ARCH}")
foreach(_gf_arch_variable IN ITEMS GUI_FORMS_WINDOWS_ARCH HARNESS_WINDOWS_ARCH HARNESS_WINDOWS_NATIVE_ARCH)
    if(NOT _gf_windows_arch AND DEFINED ENV{${_gf_arch_variable}})
        set(_gf_windows_arch "$ENV{${_gf_arch_variable}}")
    endif()
endforeach()
if(NOT _gf_windows_arch)
    set(_gf_windows_arch "x64")
endif()
string(TOLOWER "${_gf_windows_arch}" _gf_windows_arch)
if(_gf_windows_arch STREQUAL "x64")
    set(GUI_FORMS_WINDOWS_TARGET "x86_64-pc-windows-msvc")
elseif(_gf_windows_arch STREQUAL "arm64")
    set(GUI_FORMS_WINDOWS_TARGET "aarch64-pc-windows-msvc")
    set(CMAKE_SYSTEM_NAME Windows)
    set(CMAKE_SYSTEM_PROCESSOR ARM64)
    if(CMAKE_HOST_WIN32 AND "$ENV{HARNESS_WINDOWS_NATIVE_ARCH}" STREQUAL "arm64")
        set(CMAKE_CROSSCOMPILING FALSE)
        if(NOT DEFINED CMAKE_SYSTEM_VERSION)
            set(CMAKE_SYSTEM_VERSION "${CMAKE_HOST_SYSTEM_VERSION}")
        endif()
    endif()
else()
    message(FATAL_ERROR "GUI_FORMS_WINDOWS_ARCH is x64 or arm64, not ${_gf_windows_arch}")
endif()
# The compiler that has our stx target (STXlib's own exceptions,
# src/hosted/exceptions) is named with its target: GUI_FORMS_WINDOWS_TARGET
# in the environment, <arch>-stx-windows-msvc. When that compiler is the
# pinned one, the two triples above become stx and this goes.
if(DEFINED ENV{GUI_FORMS_WINDOWS_TARGET} AND NOT "$ENV{GUI_FORMS_WINDOWS_TARGET}" STREQUAL "")
    string(REPLACE "-pc-" "-stx-" _gf_stx_target "${GUI_FORMS_WINDOWS_TARGET}")
    if(NOT "$ENV{GUI_FORMS_WINDOWS_TARGET}" STREQUAL "${GUI_FORMS_WINDOWS_TARGET}"
       AND NOT "$ENV{GUI_FORMS_WINDOWS_TARGET}" STREQUAL "${_gf_stx_target}")
        message(FATAL_ERROR "GUI_FORMS_WINDOWS_TARGET is $ENV{GUI_FORMS_WINDOWS_TARGET}; for ${_gf_windows_arch} it is "
                            "${GUI_FORMS_WINDOWS_TARGET} or ${_gf_stx_target}")
    endif()
    set(GUI_FORMS_WINDOWS_TARGET "$ENV{GUI_FORMS_WINDOWS_TARGET}")
endif()
# The architecture's name in the Visual C++ and SDK library directories and
# for llvm-lib /machine: (x64, arm64), and llvm-dlltool's -m.
set(GUI_FORMS_WINDOWS_ARCH "${_gf_windows_arch}" CACHE STRING "The Windows target: x64 or arm64 (cmake/windows-msvc-own.cmake)")
set(GUI_FORMS_WINDOWS_MACHINE "${_gf_windows_arch}")
if(_gf_windows_arch STREQUAL "arm64")
    set(GUI_FORMS_WINDOWS_DLLTOOL_MACHINE "arm64")
else()
    set(GUI_FORMS_WINDOWS_DLLTOOL_MACHINE "i386:x86-64")
endif()
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES GUI_FORMS_WINDOWS_ARCH)

# CC/CXX names intentionally match ccache's content-checked compiler identity
# (GUI.Forms' cmake/llvm22.cmake). On a windows-arm64 host the harness restores LLVM's
# own native arm64 LLVM 22.1.8 and names its bin directory in
# GUI_FORMS_WINDOWS_LLVM_BIN (template_harness windows_toolchain.py), which is
# searched first; elsewhere the variable is unset and PATH decides as before.
set(_gf_llvm_hint "")
if(DEFINED ENV{GUI_FORMS_WINDOWS_LLVM_BIN})
    file(TO_CMAKE_PATH "$ENV{GUI_FORMS_WINDOWS_LLVM_BIN}" _gf_llvm_hint)
endif()
find_program(_gf_clang NAMES clang HINTS ${_gf_llvm_hint} REQUIRED)
find_program(_gf_clangxx NAMES clang++ HINTS ${_gf_llvm_hint} REQUIRED)
get_filename_component(_gf_llvm_bin "${_gf_clang}" DIRECTORY)
# lld-link, in this order: a preset cache value (-D_gf_lld_link=<path>, or a
# wrapper toolchain file's cache entry, as tools/windows_own_runtime.py writes on a
# cross build); the GUI_FORMS_LLD_LINK environment variable; clang's own bin
# directory (LLVM's own release archive on Windows CI, LLVM's own packages); Homebrew's
# lld@22 keg beside llvm@22, where Homebrew keeps lld since it split it out of
# llvm (LLVM 22); then PATH.
if(NOT _gf_lld_link AND DEFINED ENV{GUI_FORMS_LLD_LINK})
    file(TO_CMAKE_PATH "$ENV{GUI_FORMS_LLD_LINK}" _gf_lld_link_given)
    if(NOT EXISTS "${_gf_lld_link_given}")
        message(FATAL_ERROR "GUI_FORMS_LLD_LINK is ${_gf_lld_link_given}, which does not exist")
    endif()
    set(_gf_lld_link "${_gf_lld_link_given}" CACHE FILEPATH "LLVM COFF linker" FORCE)
endif()
file(REAL_PATH "${_gf_clang}" _gf_clang_real)
get_filename_component(_gf_llvm_bin_real "${_gf_clang_real}" DIRECTORY)
# <prefix>/opt/llvm@22/bin -> <prefix>/opt/lld@22/bin, and
# <prefix>/Cellar/llvm@22/<version>/bin -> <prefix>/opt/lld@22/bin. Taken
# apart by name (cmake_path), not through "..", which the file system would
# resolve after following opt/llvm@22's symbolic link (GUI.Forms' cmake/llvm22.cmake).
cmake_path(GET _gf_llvm_bin PARENT_PATH _gf_lld_keg)
cmake_path(GET _gf_lld_keg PARENT_PATH _gf_lld_keg)
set(_gf_lld_hints "${_gf_llvm_bin}" "${_gf_llvm_bin_real}" "${_gf_lld_keg}/lld@22/bin")
set(_gf_lld_keg "${_gf_llvm_bin_real}")
foreach(_gf_level RANGE 1 4)
    cmake_path(GET _gf_lld_keg PARENT_PATH _gf_lld_keg)
endforeach()
list(APPEND _gf_lld_hints "${_gf_lld_keg}/opt/lld@22/bin")
find_program(_gf_lld_link NAMES lld-link HINTS ${_gf_lld_hints} NO_DEFAULT_PATH)
find_program(_gf_lld_link NAMES lld-link)
if(NOT _gf_lld_link)
    message(FATAL_ERROR "No lld-link from LLVM 22 beside ${_gf_clang}, in Homebrew's lld@22 or on PATH. "
                        "Install lld 22 (Homebrew: lld@22; Windows: LLVM's own release archive), or name it with "
                        "-D_gf_lld_link=<path> or the GUI_FORMS_LLD_LINK environment variable.")
endif()
# The driver finds lld-link beside itself, then on PATH; when it lives
# elsewhere (Homebrew's lld@22), -B names its directory to every link.
get_filename_component(_gf_lld_link_bin "${_gf_lld_link}" DIRECTORY)
file(REAL_PATH "${_gf_lld_link_bin}" _gf_lld_link_bin_real)
if(_gf_lld_link_bin_real STREQUAL _gf_llvm_bin_real OR _gf_lld_link_bin STREQUAL _gf_llvm_bin)
    set(_gf_lld_driver_flags "")
else()
    set(_gf_lld_driver_flags " \"-B${_gf_lld_link_bin}\"")
endif()
find_program(_gf_llvm_ar NAMES llvm-ar HINTS "${_gf_llvm_bin}" NO_DEFAULT_PATH REQUIRED)
find_program(_gf_llvm_ranlib NAMES llvm-ranlib HINTS "${_gf_llvm_bin}" NO_DEFAULT_PATH REQUIRED)
find_program(_gf_llvm_lib NAMES llvm-lib HINTS "${_gf_llvm_bin}" NO_DEFAULT_PATH REQUIRED)
find_program(_gf_llvm_rc NAMES llvm-rc HINTS "${_gf_llvm_bin}" NO_DEFAULT_PATH REQUIRED)
find_program(_gf_llvm_mt NAMES llvm-mt HINTS "${_gf_llvm_bin}" NO_DEFAULT_PATH)
set(CMAKE_C_COMPILER "${_gf_clang}" CACHE FILEPATH "LLVM C driver")
set(CMAKE_CXX_COMPILER "${_gf_clangxx}" CACHE FILEPATH "LLVM C++ driver")
set(CMAKE_C_COMPILER_TARGET "${GUI_FORMS_WINDOWS_TARGET}")
set(CMAKE_CXX_COMPILER_TARGET "${GUI_FORMS_WINDOWS_TARGET}")
set(CMAKE_LINKER "${_gf_lld_link}" CACHE FILEPATH "LLVM COFF linker")
set(CMAKE_LINKER_TYPE LLD)
# CMake's rules for a GNU-style clang driver on this target archive with
# ar's command line (Platform/Windows-Clang.cmake: "<CMAKE_AR> qc"), so the
# archiver is llvm-ar; its COFF archives are what llvm-lib writes.
# llvm-lib makes the import libraries from .def files (GUI_FORMS_LLVM_LIB).
set(CMAKE_AR "${_gf_llvm_ar}" CACHE FILEPATH "LLVM archiver")
set(CMAKE_RANLIB "${_gf_llvm_ranlib}" CACHE FILEPATH "LLVM archive indexer")
set(CMAKE_RC_COMPILER "${_gf_llvm_rc}" CACHE FILEPATH "LLVM resource compiler")
if(_gf_llvm_mt)
    set(CMAKE_MT "${_gf_llvm_mt}" CACHE FILEPATH "LLVM manifest tool")
endif()
set(GUI_FORMS_LLVM_LIB "${_gf_llvm_lib}" CACHE FILEPATH "LLVM import library writer")


# --- the runtime ----------------------------------------------------------------
set(GUI_FORMS_MSVC_RUNTIME "OWN" CACHE STRING "STXlib's runtime and headers only (cmake/windows-msvc-own.cmake)" FORCE)
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES GUI_FORMS_MSVC_RUNTIME GUI_FORMS_OWN_RUNTIME_SOURCE
     GUI_FORMS_OWN_RUNTIME_PREFIX GUI_FORMS_LIBCXX_PREFIX GUI_FORMS_LINK_MAP)
# The settings tools/windows_own_runtime.py build prints (and appends to
# $GITHUB_ENV): taken from the environment when not given as cache entries, so
# a consumer such as stx names only this file.
foreach(_gf_own_setting IN ITEMS GUI_FORMS_OWN_RUNTIME_SOURCE GUI_FORMS_OWN_RUNTIME_PREFIX)
    if(NOT ${_gf_own_setting} AND DEFINED ENV{${_gf_own_setting}})
        file(TO_CMAKE_PATH "$ENV{${_gf_own_setting}}" ${_gf_own_setting})
    endif()
endforeach()
set(GUI_FORMS_OWN_RUNTIME_SOURCE "${GUI_FORMS_OWN_RUNTIME_SOURCE}" CACHE PATH
    "STXlib source with the C library and Windows API headers and export lists (cmake/windows-msvc-own.cmake)")
set(GUI_FORMS_OWN_RUNTIME_PREFIX "${GUI_FORMS_OWN_RUNTIME_PREFIX}" CACHE PATH
    "STXlib's own_runtime build tree (startup, runtime, import libraries); empty for the bootstrap")
if(NOT GUI_FORMS_LIBCXX_PREFIX AND DEFINED ENV{GUI_FORMS_LIBCXX_PREFIX})
    file(TO_CMAKE_PATH "$ENV{GUI_FORMS_LIBCXX_PREFIX}" GUI_FORMS_LIBCXX_PREFIX)
endif()
set(GUI_FORMS_LIBCXX_PREFIX "${GUI_FORMS_LIBCXX_PREFIX}" CACHE PATH
    "libc++ 22 for ${GUI_FORMS_WINDOWS_TARGET} (static, _LIBCPP_NO_VCRUNTIME); empty while it is built")
option(GUI_FORMS_LINK_MAP "Write a link map beside every image (lld-link /lldmap)" OFF)

set(_gf_own_crt_include "${GUI_FORMS_OWN_RUNTIME_SOURCE}/src/hosted/windows/crt/include")
set(_gf_own_api_include "${GUI_FORMS_OWN_RUNTIME_SOURCE}/src/hosted/windows/api/include")
if(NOT EXISTS "${_gf_own_crt_include}/stdlib.h")
    message(FATAL_ERROR "GUI_FORMS_MSVC_RUNTIME=OWN: no C library headers at ${_gf_own_crt_include} "
                        "(set GUI_FORMS_OWN_RUNTIME_SOURCE to an STXlib source with src/hosted/windows/crt)")
endif()
if(NOT EXISTS "${_gf_own_api_include}/windows.h")
    message(FATAL_ERROR "GUI_FORMS_MSVC_RUNTIME=OWN: no Windows API headers at ${_gf_own_api_include}")
endif()

# clang's resource directory (its stddef.h, stdarg.h, intrinsics), which
# -nostdinc drops with everything else.
execute_process(COMMAND "${_gf_clang}" --target=${GUI_FORMS_WINDOWS_TARGET} -print-resource-dir
    OUTPUT_VARIABLE _gf_resource_dir OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE _gf_resource_result)
if(NOT _gf_resource_result EQUAL 0 OR NOT EXISTS "${_gf_resource_dir}/include/stddef.h")
    message(FATAL_ERROR "clang reports no resource directory (${_gf_resource_dir})")
endif()
file(TO_CMAKE_PATH "${_gf_resource_dir}" _gf_resource_dir)

# --- compile ------------------------------------------------------------------
set(_gf_own_c_includes
    "-nostdinc -isystem \"${_gf_resource_dir}/include\" -isystem \"${_gf_own_crt_include}\" -isystem \"${_gf_own_api_include}\"")
set(CMAKE_C_FLAGS_INIT "${_gf_own_c_includes}")
set(CMAKE_ASM_FLAGS_INIT "${_gf_own_c_includes}")
if(GUI_FORMS_LIBCXX_PREFIX)
    if(NOT EXISTS "${GUI_FORMS_LIBCXX_PREFIX}/include/c++/v1/__config_site")
        message(FATAL_ERROR "No libc++ headers at ${GUI_FORMS_LIBCXX_PREFIX}/include/c++/v1")
    endif()
    file(STRINGS "${GUI_FORMS_LIBCXX_PREFIX}/include/c++/v1/__config_site" _gf_no_vcruntime
         REGEX "^#define _LIBCPP_NO_VCRUNTIME")
    if(NOT _gf_no_vcruntime)
        message(FATAL_ERROR "GUI_FORMS_MSVC_RUNTIME=OWN needs a libc++ built with _LIBCPP_NO_VCRUNTIME "
                            "(${GUI_FORMS_LIBCXX_PREFIX})")
    endif()
    # libc++ first, then the C search order above. The archives are named on
    # the link by path, so libc++'s automatic library directive is off.
    # -nostdinc (in the C flags) already drops the C++ directories too; a
    # -nostdinc++ beside it is reported unused, an error under
    # GUI_FORMS_WARNINGS_AS_ERRORS.
    set(CMAKE_CXX_FLAGS_INIT
        "-isystem \"${GUI_FORMS_LIBCXX_PREFIX}/include/c++/v1\" ${_gf_own_c_includes} -D_LIBCPP_NO_AUTO_LINK")
else()
    # The bootstrap that builds libc++ names libc++'s own headers itself.
    set(CMAKE_CXX_FLAGS_INIT "${_gf_own_c_includes}")
endif()
# Resource scripts: CMake preprocesses them with clang and compiles them with
# llvm-rc, passing the same flags to both, so the headers are given as -I.
set(CMAKE_RC_FLAGS_INIT "-I \"${_gf_own_api_include}\" -I \"${_gf_own_crt_include}\"")
# No runtime-library choice: CMake would otherwise add -D_DLL, -D_MT and a
# --dependent-lib directive for Microsoft's msvcrt (Platform/Windows-Clang).
set(CMAKE_MSVC_RUNTIME_LIBRARY "" CACHE STRING "No Microsoft runtime library (own runtime)" FORCE)

# --- link ---------------------------------------------------------------------
# The empty directory both detected roots are pointed at (see above).
set(_gf_no_microsoft_root "${CMAKE_BINARY_DIR}/gui_forms_no_microsoft_root")
file(MAKE_DIRECTORY "${_gf_no_microsoft_root}")
# _gf_lld_driver_flags: -B naming lld-link's directory when it is not
# clang's (above).
set(_gf_link "-fuse-ld=lld -nostdlib${_gf_lld_driver_flags}")
string(APPEND _gf_link " -Xmicrosoft-visualc-tools-root \"${_gf_no_microsoft_root}\"")
string(APPEND _gf_link " -Xmicrosoft-windows-sdk-root \"${_gf_no_microsoft_root}\" -Xmicrosoft-windows-sdk-version 10.0.0.0")
string(APPEND _gf_link " -Xlinker /NODEFAULTLIB")
set(_gf_own_libraries "")
if(GUI_FORMS_OWN_RUNTIME_PREFIX)
    set(_gf_own_lib "${GUI_FORMS_OWN_RUNTIME_PREFIX}/lib")
    foreach(_gf_required IN ITEMS stx_msvc_startup.lib stxlib_msvc_runtime_static.lib
                                  stxlib_msvc_runtime_module.lib stxlib_libc.lib kernel32.lib)
        if(NOT EXISTS "${_gf_own_lib}/${_gf_required}")
            message(FATAL_ERROR "GUI_FORMS_MSVC_RUNTIME=OWN: ${_gf_own_lib} has no ${_gf_required} "
                                "(build STXlib's src/hosted/windows/own_runtime into GUI_FORMS_OWN_RUNTIME_PREFIX)")
        endif()
    endforeach()
    if(NOT GUI_FORMS_LIBCXX_PREFIX OR NOT EXISTS "${GUI_FORMS_LIBCXX_PREFIX}/lib/libc++.lib")
        message(FATAL_ERROR "GUI_FORMS_MSVC_RUNTIME=OWN links a static libc++: set GUI_FORMS_LIBCXX_PREFIX")
    endif()
    # A target's own system libraries (-lbcrypt, mincore, uiautomationcore)
    # are found here by name.
    string(APPEND _gf_link " -Xlinker \"/LIBPATH:${_gf_own_lib}\"")
    # Everything the prefix built: the startup objects, the runtime, its
    # per-image pieces, builtins, the static GUID data and every import
    # library. lld-link reads an archive member only for a symbol still
    # undefined, so naming them all adds nothing an image does not use.
    file(GLOB _gf_own_archives LIST_DIRECTORIES false "${_gf_own_lib}/*.lib")
    list(SORT _gf_own_archives)
    foreach(_gf_archive IN LISTS _gf_own_archives)
        string(APPEND _gf_own_libraries " \"${_gf_archive}\"")
    endforeach()
    file(GLOB _gf_libcxx_archives LIST_DIRECTORIES false "${GUI_FORMS_LIBCXX_PREFIX}/lib/*.lib")
    list(SORT _gf_libcxx_archives)
    set(_gf_libcxx_libraries "")
    foreach(_gf_archive IN LISTS _gf_libcxx_archives)
        string(APPEND _gf_libcxx_libraries " \"${_gf_archive}\"")
    endforeach()
    # The platform module replaces the _INIT values with its own Windows
    # library list (Platform/Windows-Clang.cmake), so the cache values are
    # given here.
    set(CMAKE_CXX_STANDARD_LIBRARIES "${_gf_libcxx_libraries}${_gf_own_libraries}"
        CACHE STRING "libc++, STXlib's runtime and the import libraries (cmake/windows-msvc-own.cmake)" FORCE)
    set(CMAKE_C_STANDARD_LIBRARIES "${_gf_own_libraries}"
        CACHE STRING "STXlib's runtime and the import libraries (cmake/windows-msvc-own.cmake)" FORCE)
    if(GUI_FORMS_LINK_MAP)
        string(APPEND _gf_link " -Xlinker /lldmap")
    endif()
else()
    # The bootstrap links nothing: configure checks compile static libraries.
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    set(CMAKE_CXX_STANDARD_LIBRARIES "" CACHE STRING "Nothing is linked in the bootstrap" FORCE)
    set(CMAKE_C_STANDARD_LIBRARIES "" CACHE STRING "Nothing is linked in the bootstrap" FORCE)
endif()
set(CMAKE_EXE_LINKER_FLAGS_INIT "${_gf_link}")
# Programs are linked without an import library
# (cmake/windows-msvc-own-rules.cmake, read after the platform's rules).
set(CMAKE_USER_MAKE_RULES_OVERRIDE "${CMAKE_CURRENT_LIST_DIR}/windows-msvc-own-rules.cmake")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_gf_link}")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "${_gf_link}")

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)

# On the stx target a function without an unwind record stops an exception
# that reaches it, and clang leaves the record out of some that cannot throw.
if(GUI_FORMS_WINDOWS_TARGET MATCHES "-stx-")
    string(APPEND CMAKE_C_FLAGS_INIT " -fasynchronous-unwind-tables")
    string(APPEND CMAKE_CXX_FLAGS_INIT " -fasynchronous-unwind-tables")
endif()
