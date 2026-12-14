# STXlib's C library for the Windows MSVC targets (stxlib_libc, static): the
# functions src/hosted/windows/crt/include declares, over kernel32, with
# llvm-libc's portable core compiled in (README.md). Added by
# src/hosted/windows/own_runtime and by the conformance suite
# (tests/msvc_runtime), both configured with the own-runtime toolchain mode,
# which gives -nostdinc, the C headers and libc++'s headers.
#
# STXLIB_LLVM_LIBC_SOURCE names the libc folder of the pinned LLVM source
# (tools/windows_own_runtime.py and GUI.Forms' tools/own_runtime.py pass it).
#
# libc/*.cpp with llvm-libc's headers (shared/ and src/__support, header
# only) and the one llvm-libc source with out-of-line definitions it calls
# (src/time/time_utils.cpp). llvm-libc's names live in their own namespace;
# its errno is the system's (ours, errors.cpp). No llvm-libc entry point is
# compiled: the C names are libc/*.cpp's functions. -fno-builtin keeps the
# compiler from turning the library's loops into calls to the functions they
# define; -fno-math-errno lets __builtin_sqrt and the like be instructions.
# printf's wide-character, strerror (%m) and write-count (%n) conversions
# are compiled out: %ls and %lc are format.cpp's own (UTF-16 wchar_t), and
# %n is refused.

if(NOT STXLIB_LLVM_LIBC_SOURCE OR NOT EXISTS "${STXLIB_LLVM_LIBC_SOURCE}/shared/libc_common.h")
    message(FATAL_ERROR "the C library compiles llvm-libc's portable core: set STXLIB_LLVM_LIBC_SOURCE to the "
                        "libc folder of the pinned LLVM source")
endif()

file(GLOB stxlib_libc_sources LIST_DIRECTORIES false "${CMAKE_CURRENT_LIST_DIR}/*.cpp")
list(SORT stxlib_libc_sources)
add_library(stxlib_libc STATIC ${stxlib_libc_sources} "${STXLIB_LLVM_LIBC_SOURCE}/src/time/time_utils.cpp")
set_target_properties(stxlib_libc PROPERTIES OUTPUT_NAME stxlib_libc)
target_include_directories(stxlib_libc PRIVATE "${CMAKE_CURRENT_LIST_DIR}" "${STXLIB_LLVM_LIBC_SOURCE}")
target_compile_features(stxlib_libc PRIVATE cxx_std_20)
target_compile_definitions(stxlib_libc PRIVATE
    LIBC_NAMESPACE=__llvm_libc_stxlib
    LIBC_ERRNO_MODE=LIBC_ERRNO_MODE_SYSTEM_INLINE
    LIBC_COPT_PRINTF_DISABLE_WIDE
    LIBC_COPT_PRINTF_DISABLE_STRERROR
    LIBC_COPT_PRINTF_DISABLE_WRITE_INT)
target_compile_options(stxlib_libc PRIVATE -fno-builtin -fno-math-errno -fno-rtti -fno-exceptions
    -Wno-ignored-attributes -Wno-unknown-attributes)
# _callnewh calls the new handler, which may throw: its frame unwinds.
set_source_files_properties("${CMAKE_CURRENT_LIST_DIR}/new_handler.cpp" PROPERTIES
    COMPILE_OPTIONS "-fexceptions;-fcxx-exceptions")
