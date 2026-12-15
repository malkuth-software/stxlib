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

# The heap backend (heap/heap.hpp, README.md "Heap"): stx_minmallocpp, this
# image's own copy, by default; the sanitizer's allocator when the flags
# enable AddressSanitizer (compiler-rt then defines malloc and its family);
# the process heap only when asked.
# The sanitizer backend needs AddressSanitizer's malloc, and the other two
# define malloc themselves, which AddressSanitizer's runtime also does: a
# choice that does not match the flags stops the configuration.
if("${CMAKE_C_FLAGS} ${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_INIT}" MATCHES "-fsanitize=[^ ]*address")
    set(stxlib_libc_address_sanitizer ON)
    set(stxlib_libc_heap_default sanitizer)
else()
    set(stxlib_libc_address_sanitizer OFF)
    set(stxlib_libc_heap_default minmallocpp)
endif()
set(STXLIB_LIBC_HEAP ${stxlib_libc_heap_default} CACHE STRING "The C library's heap: minmallocpp, sanitizer or process")
set_property(CACHE STXLIB_LIBC_HEAP PROPERTY STRINGS minmallocpp sanitizer process)
if(NOT STXLIB_LIBC_HEAP MATCHES "^(minmallocpp|sanitizer|process)$")
    message(FATAL_ERROR "STXLIB_LIBC_HEAP must be minmallocpp, sanitizer or process")
endif()
if(stxlib_libc_address_sanitizer AND NOT STXLIB_LIBC_HEAP STREQUAL "sanitizer")
    message(FATAL_ERROR "STXLIB_LIBC_HEAP=${STXLIB_LIBC_HEAP} with -fsanitize=address: AddressSanitizer defines "
                        "malloc too; use STXLIB_LIBC_HEAP=sanitizer")
endif()
if(NOT stxlib_libc_address_sanitizer AND STXLIB_LIBC_HEAP STREQUAL "sanitizer")
    message(FATAL_ERROR "STXLIB_LIBC_HEAP=sanitizer needs -fsanitize=address in the compile flags: without it "
                        "nothing defines malloc")
endif()

get_filename_component(stxlib_libc_root "${CMAKE_CURRENT_LIST_DIR}/../../../.." ABSOLUTE)
file(GLOB stxlib_libc_sources LIST_DIRECTORIES false "${CMAKE_CURRENT_LIST_DIR}/*.cpp")
list(SORT stxlib_libc_sources)
list(APPEND stxlib_libc_sources "${CMAKE_CURRENT_LIST_DIR}/heap/${STXLIB_LIBC_HEAP}.cpp")
if(STXLIB_LIBC_HEAP STREQUAL "minmallocpp")
    # The allocator's own sources, this library's copy: the namespace and the
    # TLS callback renamed (heap/minmallocpp.cpp says why), the options the
    # allocator's default build has (no fixed region, no checks).
    set(stxlib_libc_minmallocpp_sources
        "${stxlib_libc_root}/src/state/stx_minmallocpp/allocator.cpp"
        "${stxlib_libc_root}/src/state/stx_minmallocpp/heap.cpp"
        "${stxlib_libc_root}/src/state/stx_minmallocpp/region.cpp"
        "${stxlib_libc_root}/src/hosted/windows/minmallocpp_os_windows.cpp")
    list(APPEND stxlib_libc_sources ${stxlib_libc_minmallocpp_sources})
endif()
add_library(stxlib_libc STATIC ${stxlib_libc_sources} "${STXLIB_LLVM_LIBC_SOURCE}/src/time/time_utils.cpp")
set_target_properties(stxlib_libc PROPERTIES OUTPUT_NAME stxlib_libc)
target_include_directories(stxlib_libc PRIVATE "${CMAKE_CURRENT_LIST_DIR}" "${STXLIB_LLVM_LIBC_SOURCE}"
    "${stxlib_libc_root}/src" "${stxlib_libc_root}/include")
if(STXLIB_LIBC_HEAP STREQUAL "minmallocpp")
    target_compile_definitions(stxlib_libc PRIVATE stx_minmallocpp=stxlib_libc_minmallocpp STXLIB_MINMALLOCPP_LIBC_COPY)
elseif(STXLIB_LIBC_HEAP STREQUAL "sanitizer")
    target_compile_definitions(stxlib_libc PRIVATE STXLIB_LIBC_SANITIZER_ALLOCATOR)
endif()
message(STATUS "STXlib C library: heap ${STXLIB_LIBC_HEAP}")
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
