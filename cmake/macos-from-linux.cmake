# STXlib and its consumers for macOS 14.0 and later, arm64 (arm64-apple-macos14.0)
# and x86_64 (x86_64-apple-macos14.0), built on Linux, Windows or a Mac with LLVM's
# tools and no Apple SDK on the build host: the Go method (CrossCompileOSX
# provenance/policy.json, amendment 4; owner, 2026-12-15). Every header and
# library description the build reads is STXlib's:
#   - the macOS API declarations, generated on a Mac from facts observed
#     against the installed SDK (src/hosted/macos/api/include, written by
#     tools/macos_api/generate.py; GENERATION.json records the run);
#   - the install-name table those facts include (api/install_names.json),
#     from which each link writes its own consumer request: one text stub per
#     library listing only the symbols the program imports
#     (tools/macos_api/link_by_name.py, the link launcher below);
#   - libc++, libc++abi, libunwind and compiler-rt's builtins of LLVM 23.1.7,
#     static, built against those headers (tools/macos_runtimes).
# Nothing from Apple is read: no SDK header, stub, module map or library.
#
#   cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=<stxlib>/cmake/macos-from-linux.cmake \
#         -DSTXMAC_ARCH=arm64 -DSTXMAC_RUNTIMES_PREFIX=<prefix>
#
# Settings (cache entries, else the environment; all forwarded to try_compile):
#   STXMAC_ARCH             arm64 or x86_64 (default arm64);
#   STXMAC_API              the generated API tree (default: this checkout's
#                           src/hosted/macos/api);
#   STXMAC_RUNTIMES_PREFIX  the runtimes' install: include/c++/v1 and
#                           lib/libc++.a, libc++abi.a, libunwind.a,
#                           libclang_rt.osx.a (tools/macos_runtimes). Empty
#                           is the bootstrap: the C and API headers only, for
#                           building the runtimes themselves (nothing is
#                           linked, and try_compile builds static libraries);
#   STXMAC_LLVM_BIN         the directory of clang, clang++, ld64.lld,
#                           llvm-ar, llvm-ranlib, llvm-nm, llvm-otool and
#                           llvm-install-name-tool (default: clang's on PATH);
#   STXMAC_WORK             where the link requests and the build's sysroot
#                           directory go (default <top build>/stxmac);
#   STXMAC_FIND_ROOTS       more prefixes find_library and find_path search
#                           (installed packages: STXlib's, stx's), a list;
#   STXMAC_SANITIZE         the sanitizers a sanitized build links, a list of
#                           address, undefined and thread (default none): the
#                           runtimes' dylibs (lib/darwin, build_sanitizers.py)
#                           are copied into STXMAC_WORK/sanitizers, linked by
#                           path and found through an rpath to that copy. The
#                           build still passes -fsanitize itself; -nostdlib
#                           keeps clang from adding a runtime of its own.
#
# Include order: libc++'s headers (C++ and Objective-C++), clang's resource
# headers, then the generated declarations. -nostdinc drops every directory
# the driver would add; --no-default-config ignores clang configuration
# files of the host.
#
# The sysroot is a directory of this build holding only SDKSettings.json,
# which we write with the SDK version the facts were observed against
# (GENERATION.json sdk_version): clang reads it for the SDK field of
# LC_BUILD_VERSION, which AppKit consults for its behaviour defaults. Its
# SupportedTargets names the triples the SDK serves, as Apple's does: clang
# 23 checks the target against them (-Wincompatible-sysroot), and without
# them it assumes the SDK serves x86_64 only, as SDKs before macOS 10.15 did,
# so every arm64 compile warned "using sysroot for 'macosx15.4' but
# targeting 'arm64-apple-macosx14.0.0'".
#
# Link: -nostdlib (no -lSystem, no -lobjc, no compiler-rt of the host), the
# runtimes' archives named on every link, and the link launcher, which adds
# the consumer request and drops -framework and the system library flags
# that CMake's framework targets add.

if(CMAKE_VERSION VERSION_LESS 3.21)
    message(FATAL_ERROR "cmake/macos-from-linux.cmake needs CMake 3.21 (link launchers)")
endif()

macro(_stxmac_setting name default)
    if(NOT DEFINED ${name} OR "${${name}}" STREQUAL "")
        if(DEFINED ENV{${name}})
            set(${name} "$ENV{${name}}")
        else()
            set(${name} "${default}")
        endif()
    endif()
    set(ENV{${name}} "${${name}}")
    list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES ${name})
endmacro()

get_filename_component(_stxmac_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
_stxmac_setting(STXMAC_ARCH "arm64")
_stxmac_setting(STXMAC_API "${_stxmac_root}/src/hosted/macos/api")
_stxmac_setting(STXMAC_RUNTIMES_PREFIX "")
_stxmac_setting(STXMAC_LLVM_BIN "")
_stxmac_setting(STXMAC_WORK "${CMAKE_BINARY_DIR}/stxmac")
_stxmac_setting(STXMAC_FIND_ROOTS "")
_stxmac_setting(STXMAC_SANITIZE "")
file(TO_CMAKE_PATH "${STXMAC_API}" STXMAC_API)
file(TO_CMAKE_PATH "${STXMAC_WORK}" STXMAC_WORK)

if(NOT STXMAC_ARCH MATCHES "^(arm64|x86_64)$")
    message(FATAL_ERROR "STXMAC_ARCH is arm64 or x86_64, not ${STXMAC_ARCH}")
endif()
foreach(_stxmac_required include/stxmac/system.h include/stxmac/frameworks.h include/stxmac/supplement.h
        install_names.json GENERATION.json)
    if(NOT EXISTS "${STXMAC_API}/${_stxmac_required}")
        message(FATAL_ERROR "STXMAC_API (${STXMAC_API}) lacks ${_stxmac_required}: generate it on a Mac with "
                            "tools/macos_api/generate.py (tools/macos_api/README.md)")
    endif()
endforeach()

# --- the target ------------------------------------------------------------------
set(STXMAC_MINIMUM "14.0")
set(STXMAC_TARGET "${STXMAC_ARCH}-apple-macos${STXMAC_MINIMUM}")
set(CMAKE_SYSTEM_NAME Darwin)
# Darwin 23 is macOS 14, the minimum.
set(CMAKE_SYSTEM_VERSION 23.0.0)
set(CMAKE_SYSTEM_PROCESSOR "${STXMAC_ARCH}")
set(CMAKE_OSX_ARCHITECTURES "${STXMAC_ARCH}" CACHE STRING "The macOS target architecture (cmake/macos-from-linux.cmake)" FORCE)
set(CMAKE_OSX_DEPLOYMENT_TARGET "${STXMAC_MINIMUM}" CACHE STRING "Minimum macOS (cmake/macos-from-linux.cmake)" FORCE)

file(READ "${STXMAC_API}/GENERATION.json" _stxmac_generation)
string(JSON STXMAC_SDK_VERSION GET "${_stxmac_generation}" sdk_version)
set(_stxmac_sysroot "${STXMAC_WORK}/sysroot")
string(CONCAT _stxmac_settings "{\n  \"CanonicalName\": \"macosx${STXMAC_SDK_VERSION}\",\n  \"Version\": \"${STXMAC_SDK_VERSION}\",\n"
                     "  \"MaximumDeploymentTarget\": \"${STXMAC_SDK_VERSION}.99\",\n"
                     "  \"SupportedTargets\": {\n    \"macosx\": {\n      \"Archs\": [\"arm64\", \"x86_64\"],\n"
                     "      \"LLVMTargetTripleVendor\": \"apple\",\n      \"LLVMTargetTripleSys\": \"macosx\",\n"
                     "      \"MinimumDeploymentTarget\": \"${STXMAC_MINIMUM}\"\n    }\n  }\n}\n")
file(CONFIGURE OUTPUT "${_stxmac_sysroot}/SDKSettings.json" CONTENT "${_stxmac_settings}" @ONLY)
set(CMAKE_OSX_SYSROOT "${_stxmac_sysroot}" CACHE PATH "The build's sysroot: SDKSettings.json only (cmake/macos-from-linux.cmake)" FORCE)

# --- the tools -------------------------------------------------------------------
set(_stxmac_hints "")
if(STXMAC_LLVM_BIN)
    file(TO_CMAKE_PATH "${STXMAC_LLVM_BIN}" _stxmac_hints)
endif()
find_program(_stxmac_clang NAMES clang HINTS ${_stxmac_hints} REQUIRED)
get_filename_component(_stxmac_bin "${_stxmac_clang}" DIRECTORY)
# llvm-otool is llvm-objdump and llvm-install-name-tool is llvm-objcopy under
# another name; a package without the second names gets them in this build.
foreach(_stxmac_pair llvm-otool:llvm-objdump llvm-install-name-tool:llvm-objcopy)
    string(REPLACE ":" ";" _stxmac_pair "${_stxmac_pair}")
    list(GET _stxmac_pair 0 _stxmac_alias)
    list(GET _stxmac_pair 1 _stxmac_program)
    find_program(_stxmac_alias_of NAMES ${_stxmac_program} HINTS "${_stxmac_bin}" NO_CACHE REQUIRED NO_DEFAULT_PATH)
    get_filename_component(_stxmac_suffix "${_stxmac_alias_of}" LAST_EXT)
    if(NOT CMAKE_HOST_WIN32)
        set(_stxmac_suffix "")
    endif()
    if(NOT EXISTS "${_stxmac_bin}/${_stxmac_alias}${_stxmac_suffix}")
        file(MAKE_DIRECTORY "${STXMAC_WORK}/tools")
        file(CREATE_LINK "${_stxmac_alias_of}" "${STXMAC_WORK}/tools/${_stxmac_alias}${_stxmac_suffix}"
             SYMBOLIC COPY_ON_ERROR)
    endif()
    unset(_stxmac_alias_of)
endforeach()
foreach(_stxmac_tool clang++ ld64.lld llvm-ar llvm-ranlib llvm-nm llvm-otool llvm-install-name-tool llvm-strip)
    string(MAKE_C_IDENTIFIER "${_stxmac_tool}" _stxmac_variable)
    find_program(_stxmac_${_stxmac_variable} NAMES ${_stxmac_tool} HINTS "${_stxmac_bin}" ${_stxmac_hints}
                 "${STXMAC_WORK}/tools" REQUIRED NO_DEFAULT_PATH)
endforeach()
find_program(_stxmac_python NAMES python3 REQUIRED)
set(CMAKE_C_COMPILER "${_stxmac_clang}")
set(CMAKE_CXX_COMPILER "${_stxmac_clang__}")
set(CMAKE_OBJC_COMPILER "${_stxmac_clang}")
set(CMAKE_OBJCXX_COMPILER "${_stxmac_clang__}")
set(CMAKE_ASM_COMPILER "${_stxmac_clang}")
foreach(_stxmac_lang C CXX OBJC OBJCXX ASM)
    set(CMAKE_${_stxmac_lang}_COMPILER_TARGET "${STXMAC_TARGET}")
endforeach()
set(CMAKE_AR "${_stxmac_llvm_ar}" CACHE FILEPATH "llvm-ar (cmake/macos-from-linux.cmake)" FORCE)
set(CMAKE_RANLIB "${_stxmac_llvm_ranlib}" CACHE FILEPATH "llvm-ranlib (cmake/macos-from-linux.cmake)" FORCE)
set(CMAKE_NM "${_stxmac_llvm_nm}" CACHE FILEPATH "llvm-nm (cmake/macos-from-linux.cmake)" FORCE)
set(CMAKE_STRIP "${_stxmac_llvm_strip}" CACHE FILEPATH "llvm-strip (cmake/macos-from-linux.cmake)" FORCE)
set(CMAKE_LINKER "${_stxmac_ld64_lld}" CACHE FILEPATH "ld64.lld (cmake/macos-from-linux.cmake)" FORCE)
set(CMAKE_INSTALL_NAME_TOOL "${_stxmac_llvm_install_name_tool}" CACHE FILEPATH "llvm-install-name-tool" FORCE)
set(CMAKE_OTOOL "${_stxmac_llvm_otool}" CACHE FILEPATH "llvm-otool" FORCE)
# Darwin archives (llvm-ar writes GNU archives on Linux by default), and a
# ranlib without Apple's cctools options (cmake/macos-from-linux-rules.cmake,
# read after CMake's Darwin platform rules).
set(CMAKE_USER_MAKE_RULES_OVERRIDE "${CMAKE_CURRENT_LIST_DIR}/macos-from-linux-rules.cmake")

# --- the headers -----------------------------------------------------------------
execute_process(COMMAND "${_stxmac_clang}" -print-resource-dir OUTPUT_VARIABLE _stxmac_resource
                OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
# clang takes its default linker version from the machine it was built on, and
# chooses how it calls Objective-C methods by it: named here (SDK 15.4's own),
# so every build machine compiles the same code.
set(_stxmac_driver "--no-default-config -mlinker-version=1167")
set(_stxmac_c "${_stxmac_driver} -nostdinc -isystem \"${_stxmac_resource}/include\" -isystem \"${STXMAC_API}/include\"")
set(_stxmac_cxx "${_stxmac_driver} -nostdinc -nostdinc++")
if(STXMAC_RUNTIMES_PREFIX)
    file(TO_CMAKE_PATH "${STXMAC_RUNTIMES_PREFIX}" STXMAC_RUNTIMES_PREFIX)
    set(_stxmac_cxx "${_stxmac_cxx} -isystem \"${STXMAC_RUNTIMES_PREFIX}/include/c++/v1\"")
endif()
set(_stxmac_cxx "${_stxmac_cxx} -isystem \"${_stxmac_resource}/include\" -isystem \"${STXMAC_API}/include\"")
if(STXMAC_RUNTIMES_PREFIX)
    # libunwind's own headers (libunwind.h, mach-o/compact_unwind_encoding.h), after every other.
    set(_stxmac_c "${_stxmac_c} -isystem \"${STXMAC_RUNTIMES_PREFIX}/include\"")
    set(_stxmac_cxx "${_stxmac_cxx} -isystem \"${STXMAC_RUNTIMES_PREFIX}/include\"")
endif()
set(CMAKE_C_FLAGS_INIT "${_stxmac_c}")
set(CMAKE_ASM_FLAGS_INIT "${_stxmac_c}")
set(CMAKE_OBJC_FLAGS_INIT "${_stxmac_c} -fno-objc-msgsend-class-selector-stubs")
set(CMAKE_CXX_FLAGS_INIT "${_stxmac_cxx}")
set(CMAKE_OBJCXX_FLAGS_INIT "${_stxmac_cxx} -fno-objc-msgsend-class-selector-stubs")

# --- finding --------------------------------------------------------------------------
# find_library(AppKit) finds <api>/frameworks/AppKit.framework, a directory
# holding the framework's install name; the launcher drops the -framework
# flags CMake writes for it.
set(CMAKE_FIND_ROOT_PATH "${STXMAC_API}")
if(STXMAC_RUNTIMES_PREFIX)
    list(APPEND CMAKE_FIND_ROOT_PATH "${STXMAC_RUNTIMES_PREFIX}")
endif()
foreach(_stxmac_find_root IN LISTS STXMAC_FIND_ROOTS)
    file(TO_CMAKE_PATH "${_stxmac_find_root}" _stxmac_find_root)
    list(APPEND CMAKE_FIND_ROOT_PATH "${_stxmac_find_root}")
endforeach()
# CMAKE_FRAMEWORK_PATH and not the SYSTEM one, which CMake's Darwin platform
# file sets after this.
set(CMAKE_FRAMEWORK_PATH "/frameworks")
set(CMAKE_SYSTEM_PREFIX_PATH "/")
set(CMAKE_FIND_FRAMEWORK FIRST)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE BOTH)

# --- the link ------------------------------------------------------------------------
if(NOT STXMAC_RUNTIMES_PREFIX)
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    return()
endif()
foreach(_stxmac_required include/c++/v1/__config_site lib/libc++.a lib/libc++abi.a lib/libunwind.a
        lib/libclang_rt.osx.a)
    if(NOT EXISTS "${STXMAC_RUNTIMES_PREFIX}/${_stxmac_required}")
        message(FATAL_ERROR "STXMAC_RUNTIMES_PREFIX (${STXMAC_RUNTIMES_PREFIX}) lacks ${_stxmac_required}: "
                            "build it with tools/macos_runtimes/build_runtimes.sh")
    endif()
endforeach()
string(CONCAT _stxmac_link "--no-default-config -fuse-ld=lld --ld-path=\"${_stxmac_ld64_lld}\" -nostdlib -Wl,-adhoc_codesign "
              "-Wl,-headerpad_max_install_names")
set(CMAKE_EXE_LINKER_FLAGS_INIT "${_stxmac_link}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_stxmac_link}")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "${_stxmac_link}")
set(CMAKE_LINKER_TYPE LLD)
string(CONCAT _stxmac_runtime_archives "\"${STXMAC_RUNTIMES_PREFIX}/lib/libc++.a\" \"${STXMAC_RUNTIMES_PREFIX}/lib/libc++abi.a\" "
                             "\"${STXMAC_RUNTIMES_PREFIX}/lib/libunwind.a\" \"${STXMAC_RUNTIMES_PREFIX}/lib/libclang_rt.osx.a\"")
set(_stxmac_c_archives "\"${STXMAC_RUNTIMES_PREFIX}/lib/libclang_rt.osx.a\"")
set(CMAKE_C_STANDARD_LIBRARIES_INIT "${_stxmac_c_archives}")
set(CMAKE_OBJC_STANDARD_LIBRARIES_INIT "${_stxmac_c_archives}")
set(CMAKE_CXX_STANDARD_LIBRARIES_INIT "${_stxmac_runtime_archives}")
set(CMAKE_OBJCXX_STANDARD_LIBRARIES_INIT "${_stxmac_runtime_archives}")
set(_stxmac_launcher "${_stxmac_python}" -I "${_stxmac_root}/tools/macos_api/link_by_name.py"
    --table "${STXMAC_API}/install_names.json" --arch "${STXMAC_ARCH}" --minimum "${STXMAC_MINIMUM}"
    --nm "${_stxmac_llvm_nm}" --work "${STXMAC_WORK}/requests" --)
foreach(_stxmac_lang C CXX OBJC OBJCXX)
    set(CMAKE_${_stxmac_lang}_LINKER_LAUNCHER "${_stxmac_launcher}")
endforeach()
# The sanitizer runtimes STXMAC_SANITIZE names, from a copy inside the build: a
# tree configured under the same path on the Mac that runs it finds them there.
set(_stxmac_sanitizer_dylibs "")
foreach(_stxmac_sanitizer IN LISTS STXMAC_SANITIZE)
    if(_stxmac_sanitizer STREQUAL "address")
        set(_stxmac_short asan)
    elseif(_stxmac_sanitizer STREQUAL "undefined")
        set(_stxmac_short ubsan)
    elseif(_stxmac_sanitizer STREQUAL "thread")
        set(_stxmac_short tsan)
    else()
        message(FATAL_ERROR "STXMAC_SANITIZE takes address, undefined and thread, not ${_stxmac_sanitizer}")
    endif()
    set(_stxmac_dylib "libclang_rt.${_stxmac_short}_osx_dynamic.dylib")
    if(NOT EXISTS "${STXMAC_RUNTIMES_PREFIX}/lib/darwin/${_stxmac_dylib}")
        message(FATAL_ERROR "STXMAC_RUNTIMES_PREFIX (${STXMAC_RUNTIMES_PREFIX}) lacks lib/darwin/${_stxmac_dylib}: "
                            "build it with tools/macos_runtimes/build_runtimes.sh")
    endif()
    file(COPY "${STXMAC_RUNTIMES_PREFIX}/lib/darwin/${_stxmac_dylib}" DESTINATION "${STXMAC_WORK}/sanitizers")
    string(APPEND _stxmac_sanitizer_dylibs " \"${STXMAC_WORK}/sanitizers/${_stxmac_dylib}\"")
endforeach()
if(_stxmac_sanitizer_dylibs)
    foreach(_stxmac_kind EXE SHARED MODULE)
        string(APPEND CMAKE_${_stxmac_kind}_LINKER_FLAGS_INIT " -Wl,-rpath,\"${STXMAC_WORK}/sanitizers\"")
    endforeach()
    foreach(_stxmac_lang C CXX OBJC OBJCXX)
        string(APPEND CMAKE_${_stxmac_lang}_STANDARD_LIBRARIES_INIT "${_stxmac_sanitizer_dylibs}")
    endforeach()
endif()
# libSystem's stub with every function the generated declarations carry, for a nested build that links
# without the launcher to ask which functions exist (Meson's has_function; a CMake project's own checks
# go through the launcher). Nothing that ships is linked with it.
set(STXMAC_SYSTEM_STUB "${STXMAC_WORK}/libSystem.tbd")
get_property(_stxmac_in_try_compile GLOBAL PROPERTY IN_TRY_COMPILE)
if(NOT _stxmac_in_try_compile)
    execute_process(COMMAND "${_stxmac_python}" -I "${_stxmac_root}/tools/macos_api/link_by_name.py"
                            --table "${STXMAC_API}/install_names.json" --arch "${STXMAC_ARCH}"
                            --minimum "${STXMAC_MINIMUM}" --stub "${STXMAC_SYSTEM_STUB}"
                    COMMAND_ERROR_IS_FATAL ANY)
endif()
# A static C++ runtime, as on GUI.Forms' other targets (cmake/llvm.cmake).
set(GUI_FORMS_STATIC_CXX_RUNTIME ON CACHE BOOL "The C++ runtime is linked statically" FORCE)
