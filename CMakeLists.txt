cmake_minimum_required(VERSION 3.24)
project(stxlib VERSION 1.0.4 LANGUAGES CXX)

# STXlib: the boundary library between GUI.Forms and everything outside it
# (AGENTS.md). This file builds stxlib::boundary, its interface modules and
# its tests. stxlib::algorithms (stx_auxlib's owned algorithms, copied with
# provenance) joins in a later batch.

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    set(STXLIB_TESTS_DEFAULT ON)
    # A single-configuration tree configured with no build type compiles
    # with no optimisation at all: the web tree on the NUC (configured as
    # cmake/emscripten.cmake documented, without CMAKE_BUILD_TYPE) built
    # every unit with no -O flag, so its tests ran at -O0 (conv's canon
    # render 40.7 s against 6.5 s natively, 2026-12-23). Such a tree is a
    # Release tree, as every configure in .github/workflows names one. The
    # results do not depend on it (contraction off, no fast math: Release
    # and Debug give the same bytes).
    get_property(stxlib_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
    if(NOT stxlib_multi_config AND NOT CMAKE_BUILD_TYPE)
        set(CMAKE_BUILD_TYPE Release CACHE STRING "The build type (STXlib: Release when none is named)" FORCE)
        message(STATUS "STXlib: no CMAKE_BUILD_TYPE named; building Release")
    endif()
    # Executables and DLLs side by side, so Windows finds stxlib_state and
    # the test library at run time.
    if(NOT CMAKE_RUNTIME_OUTPUT_DIRECTORY)
        set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
    endif()
else()
    set(STXLIB_TESTS_DEFAULT OFF)
endif()
option(STXLIB_TESTS "Build STXlib's tests and proof harnesses" ${STXLIB_TESTS_DEFAULT})

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "STXlib builds with Clang only (Unique, Shared and Weak are [[clang::trivial_abi]]; include/stxlib/types.hpp uses its predefined type macros)")
endif()

find_package(Threads REQUIRED)

# ---- host family ------------------------------------------------------------
# One family per build (README: macOS, glibc, musl and Windows in phase I;
# FreeBSD 15.2 joins with A1 platform-rest). Linux is glibc or musl by the C
# library's own macro. FreeBSD is named by CMAKE_SYSTEM_NAME, which CMake
# sets on a FreeBSD host and a cross toolchain file sets for a cross-build
# (template_harness harness/cmake/llvm-freebsd-x64.cmake and
# llvm-freebsd-arm64.cmake, over the appliance's sysroots). Emscripten (owner decision
# 2026-11-15, in 1.0 after M3) is named by the same variable, which
# Emscripten's own platform file sets (cmake/Modules/Platform/
# Emscripten.cmake:17 at emscripten 6.0.13); cmake/emscripten.cmake is the
# toolchain file that loads it.
include(CheckCXXSourceCompiles)
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/StxlibPythonTests.cmake")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/StxlibWebMemory.cmake")
if(WIN32)
    set(STXLIB_HOST_FAMILY windows)
elseif(APPLE)
    set(STXLIB_HOST_FAMILY macos)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    set(STXLIB_HOST_FAMILY emscripten)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    check_cxx_source_compiles("
        #include <features.h>
        #if !defined(__GLIBC__)
        #error not glibc
        #endif
        int main() { return 0; }" STXLIB_HOST_IS_GLIBC)
    if(STXLIB_HOST_IS_GLIBC)
        set(STXLIB_HOST_FAMILY glibc)
    else()
        set(STXLIB_HOST_FAMILY musl)
    endif()
elseif(CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
    set(STXLIB_HOST_FAMILY freebsd)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Haiku")
    # Haiku R1 (x86_64), cross-built on the Linux build host against a
    # sysroot copied from a Haiku installation (template_harness
    # harness/cmake/llvm-haiku-x64.cmake). libroot is the C library and the
    # kernel's interface; libbsd carries dl_iterate_phdr, libnetwork the
    # sockets.
    set(STXLIB_HOST_FAMILY haiku)
else()
    message(FATAL_ERROR "STXlib supports macOS, Linux (glibc, musl), FreeBSD, Haiku, Windows and Emscripten; ${CMAKE_SYSTEM_NAME} is not one")
endif()
message(STATUS "STXlib host family: ${STXLIB_HOST_FAMILY}")
# Haiku declares its BSD and GNU extensions (dl_iterate_phdr in
# bsd/sys/link_elf.h, pthread_getattr_np in gnu/pthread.h) only under
# _DEFAULT_SOURCE, which _GNU_SOURCE implies (bsd/features.h).
if(STXLIB_HOST_FAMILY STREQUAL "haiku")
    add_compile_definitions(_GNU_SOURCE)
endif()

# ---- verification modes -----------------------------------------------------
# Integer checks: every unsigned wrap, signed overflow, shift out of range and
# value-changing implicit conversion halts the program, except in functions
# marked STXLIB_MODULAR (src/core/checked.hpp). As stx_auxlib's mode.
option(STXLIB_INTEGER_CHECKS "Build with Clang's integer sanitizers, halting on any report" OFF)
if(STXLIB_INTEGER_CHECKS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "STXLIB_INTEGER_CHECKS requires Clang")
    endif()
    set(stxlib_integer_flags
        -fsanitize=signed-integer-overflow,unsigned-integer-overflow,shift,implicit-integer-truncation,implicit-integer-sign-change,float-cast-overflow,pointer-overflow
        -fno-sanitize-recover=all)
    add_compile_options(${stxlib_integer_flags})
    add_link_options(${stxlib_integer_flags})
endif()

# LLVM 23's post-register-allocation machine sinking can move a copy into a
# landing pad, over the exception pointer, and the catch then crashes
# (llvm/llvm-project#224802, fixed in LLVM 24 and in our gf2 package). The
# toolchain files of template_harness and GUI.Forms turn the pass off; a build
# without one of them (STXlib's own CI) gets the switch here. Never twice:
# LLVM refuses a repeated option. Windows' C++ ABI and the web have no landing
# pads.
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_VERSION MATCHES "^23\\."
   AND NOT WIN32 AND NOT EMSCRIPTEN AND NOT CMAKE_CXX_FLAGS MATCHES "-disable-postra-machine-sink")
    execute_process(COMMAND "${CMAKE_CXX_COMPILER}" --version OUTPUT_VARIABLE stxlib_clang_banner ERROR_QUIET)
    if(NOT stxlib_clang_banner MATCHES "^gf([2-9]|[1-9][0-9]+) ")
        add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:SHELL:-mllvm -disable-postra-machine-sink>")
    endif()
endif()

# AUTO switches: on in Debug and in builds whose flags enable a sanitizer.
if("${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_INIT}" MATCHES "-fsanitize=" OR STXLIB_INTEGER_CHECKS)
    set(stxlib_sanitized ON)
else()
    set(stxlib_sanitized OFF)
endif()
# ThreadSanitizer, the slowest tree, whose tests may run in more parts
# (stxlib_add_sanitizer_shards' TSAN).
if("${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_INIT}" MATCHES "-fsanitize=([a-z,]*,)?thread")
    set(stxlib_tsan ON)
else()
    set(stxlib_tsan OFF)
endif()

function(stxlib_switch name description)
    set(${name} AUTO CACHE STRING "${description}: AUTO (Debug and sanitizer builds), ON or OFF")
    set_property(CACHE ${name} PROPERTY STRINGS AUTO ON OFF)
    if(NOT ${name} MATCHES "^(AUTO|ON|OFF)$")
        message(FATAL_ERROR "${name} must be AUTO, ON or OFF")
    endif()
endfunction()

# Exception shadowing in development builds (include/stxlib/shadow.hpp):
# native traces in shadow records, exception types in records and the
# per-thread recent-failure list. Frames are recorded in every build (the
# A2 swap-in).
stxlib_switch(STXLIB_SHADOW "Shadow exceptions at the gates")
# Allocation ownership tags (include/stxlib/memory.hpp): a 16-byte tag below
# every block, checked by release.
stxlib_switch(STXLIB_ALLOCATION_TAGS "Tag and check memory::allocate blocks")
# Lock checks (include/stxlib/threads.hpp, owner decision D11): recursive
# locking and foreign unlocks of a Mutex fail fast.
stxlib_switch(STXLIB_LOCK_CHECKS "Trap recursive locking and foreign unlocks")
# The test build's fault plan (src/state/state.hpp, FaultPlan;
# src/core/fault_plan.hpp): host refusals a test asks for, at the
# boundary's own call sites, the same on every host. Set for every STXlib
# target at once (the state's layout key carries it, bit 30). It cannot
# ship: STXlib's libraries are installed only by a project that adds STXlib
# as a subproject (stx's cmake/Stxlib.cmake, tests/install_consume), and a
# subproject is refused the plan, even with STXLIB_TESTS on; STXlib's own
# tree installs no library. tests/install_consume checks both: the
# installed state's key has bit 30 clear, and a package configured with
# the plan is refused.
set(stxlib_fault_injection_default OFF)
if(STXLIB_TESTS AND CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(stxlib_fault_injection_default ON)
endif()
option(STXLIB_FAULT_INJECTION "Build the test fault plan into STXlib (its own test tree only)"
       ${stxlib_fault_injection_default})
if(STXLIB_FAULT_INJECTION AND NOT CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    message(FATAL_ERROR "STXLIB_FAULT_INJECTION is for STXlib's own test tree only: a project that adds STXlib "
                        "as a subproject installs its libraries, and the fault plan must never ship")
endif()
if(STXLIB_FAULT_INJECTION)
    add_compile_definitions(STXLIB_FAULT_INJECTION)
endif()

# The generator expression that turns a switch on for this configuration.
function(stxlib_switch_condition name out)
    if(${name} STREQUAL "ON")
        set(${out} "1" PARENT_SCOPE)
    elseif(${name} STREQUAL "OFF")
        set(${out} "0" PARENT_SCOPE)
    elseif(stxlib_sanitized)
        set(${out} "1" PARENT_SCOPE)
    else()
        set(${out} "$<CONFIG:Debug>" PARENT_SCOPE)
    endif()
endfunction()
stxlib_switch_condition(STXLIB_SHADOW stxlib_shadow_on)

# libc++ hardening (roadmap item 12; sanitizer audit 2026-12-10, finding 5's
# class): the net under every plain std container and view. In Debug and in
# sanitized builds (AUTO) every out-of-range subscript, front() or back() of
# an empty one and the other checks of the EXTENSIVE mode trap where the
# access is, which AddressSanitizer cannot see inside an allocation and
# which plain std::span and std::string_view never checked. The mode does
# not change libc++'s ABI, so units built in different modes link. NONE,
# FAST, EXTENSIVE and DEBUG choose a mode for every configuration; another
# standard library ignores the definition, and any mode but NONE also
# defines _GLIBCXX_ASSERTIONS, libstdc++'s checked subscripts. GUI.Forms
# sets the same mode (its cmake/Hardening.cmake).
set(STXLIB_LIBCXX_HARDENING AUTO CACHE STRING
    "libc++ hardening: AUTO (extensive in Debug and sanitizer builds, else none), NONE, FAST, EXTENSIVE or DEBUG")
set_property(CACHE STXLIB_LIBCXX_HARDENING PROPERTY STRINGS AUTO NONE FAST EXTENSIVE DEBUG)
if(STXLIB_LIBCXX_HARDENING STREQUAL "AUTO")
    if(stxlib_sanitized)
        add_compile_definitions(_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE _GLIBCXX_ASSERTIONS)
    else()
        add_compile_definitions($<$<CONFIG:Debug>:_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE>
                                $<$<CONFIG:Debug>:_GLIBCXX_ASSERTIONS>)
    endif()
elseif(STXLIB_LIBCXX_HARDENING MATCHES "^(NONE|FAST|EXTENSIVE|DEBUG)$")
    add_compile_definitions(_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_${STXLIB_LIBCXX_HARDENING})
    if(NOT STXLIB_LIBCXX_HARDENING STREQUAL "NONE")
        add_compile_definitions(_GLIBCXX_ASSERTIONS)
    endif()
else()
    message(FATAL_ERROR "STXLIB_LIBCXX_HARDENING must be AUTO, NONE, FAST, EXTENSIVE or DEBUG")
endif()

# The N parts of an enumeration test, side by side under ctest (STXlib CI
# budget, owner 2026-11-29: no test over a minute): <name>_0 to <name>_<N-1>,
# each running the command with `--shard K/N` (tests/shard.hpp). The parts
# partition the domain, so the proof holds when all N pass.
function(stxlib_add_shards name count)
    math(EXPR last "${count} - 1")
    foreach(shard RANGE ${last})
        add_test(NAME ${name}_${shard} COMMAND ${ARGN} --shard ${shard}/${count})
    endforeach()
endfunction()

# A test in parts by configuration (stxlib#16, 2026-12-02: the parts sized
# for about 30 s under each sanitizer). With a sanitizer it runs in
# <sanitized> parts, under ThreadSanitizer in TSAN <n> parts when given
# (TSan is the slowest tree; ASan keeps <sanitized>, so it is not split
# further than it needs), otherwise in <plain>: <name>_0 to <name>_<N-1>, each
# running the command with `--shard K/N` (tests/shard.hpp), or <name> whole
# for one part. COLLECT, for a test with checks over all its items: each
# part also gets `--tally` and writes its sums to tallies/<name>.K in the
# build tree, and <name>_collect, which a ctest fixture runs after the
# parts, combines them and makes those checks over the whole (a whole run
# makes them itself). PREPARE, with COLLECT, for a test whose parts share a
# costly input: <name>_prepare runs the command with `--prepare --tally`
# once, before the parts (a ctest fixture), and writes it beside the
# tallies for the parts to read; a whole run makes it itself. ENVIRONMENT
# and SKIP_RETURN_CODE 77 (a forced SIMD level this machine lacks) apply to
# every entry.
function(stxlib_add_sanitizer_shards name plain sanitized)
    cmake_parse_arguments(PARSE_ARGV 3 stxlib_parts "COLLECT;PREPARE" "TSAN" "ENVIRONMENT;COMMAND")
    set(count ${plain})
    if(stxlib_sanitized)
        set(count ${sanitized})
    endif()
    if(stxlib_tsan AND stxlib_parts_TSAN)
        set(count ${stxlib_parts_TSAN})
    endif()
    set(entries)
    if(count EQUAL 1)
        add_test(NAME ${name} COMMAND ${stxlib_parts_COMMAND})
        list(APPEND entries ${name})
    else()
        set(tally)
        if(stxlib_parts_COLLECT)
            file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/tallies)
            set(tally --tally ${CMAKE_CURRENT_BINARY_DIR}/tallies/${name})
        endif()
        if(stxlib_parts_PREPARE)
            add_test(NAME ${name}_prepare COMMAND ${stxlib_parts_COMMAND} --prepare ${tally})
            set_tests_properties(${name}_prepare PROPERTIES FIXTURES_SETUP ${name}_prepared)
            list(APPEND entries ${name}_prepare)
        endif()
        math(EXPR last "${count} - 1")
        foreach(shard RANGE ${last})
            add_test(NAME ${name}_${shard} COMMAND ${stxlib_parts_COMMAND} --shard ${shard}/${count} ${tally})
            list(APPEND entries ${name}_${shard})
            if(stxlib_parts_COLLECT)
                set_tests_properties(${name}_${shard} PROPERTIES FIXTURES_SETUP ${name}_tallies)
            endif()
            if(stxlib_parts_PREPARE)
                set_tests_properties(${name}_${shard} PROPERTIES FIXTURES_REQUIRED ${name}_prepared)
            endif()
        endforeach()
        if(stxlib_parts_COLLECT)
            add_test(NAME ${name}_collect COMMAND ${stxlib_parts_COMMAND} --collect ${count} ${tally})
            set_tests_properties(${name}_collect PROPERTIES FIXTURES_REQUIRED ${name}_tallies)
            list(APPEND entries ${name}_collect)
        endif()
    endif()
    if(stxlib_parts_ENVIRONMENT)
        set_tests_properties(${entries} PROPERTIES ENVIRONMENT "${stxlib_parts_ENVIRONMENT}")
    endif()
    set_tests_properties(${entries} PROPERTIES SKIP_RETURN_CODE 77)
endfunction()
stxlib_switch_condition(STXLIB_ALLOCATION_TAGS stxlib_tags_on)
stxlib_switch_condition(STXLIB_LOCK_CHECKS stxlib_lock_checks_on)

# STXlib's own code is built without exceptions in every build (AGENTS.md:
# release builds of everything ours use no exceptions; for STXlib from the
# start). The exceptions are src/core/exception_shadow.cpp, which records
# exceptions for gates instantiated in consumers built with them, and
# src/core/optional_copy.cpp, Optional's guarded copy (one guard for every
# consumer, so optional.hpp has no exception-dependent branch), and only
# while STXLIB_EXCEPTIONS is ON (below).
set(STXLIB_EXCEPTION_RECORDER src/core/exception_shadow.cpp src/core/optional_copy.cpp)
# The C++ runtime's replaceable allocation functions, built with exceptions
# in every configuration, STXLIB_EXCEPTIONS OFF included: the standard has
# the throwing forms of operator new throw std::bad_alloc and the nothrow
# forms catch it from a new-handler ([new.delete.single]), whatever the
# program's own code does. Windows builds them so in the C++ runtime's own
# targets (src/hosted/windows/msvc_runtime, new_delete.cpp's parts); the
# web's parts are stxlib_state's (new_delete_emscripten.cpp, below). This
# list is that class, and nothing else may join it: the exception flag
# check allows it by name, as stxlib_no_exception_symbols allows its objects.
set(STXLIB_CXX_RUNTIME_ALLOCATION_SOURCES)

set(stxlib_warnings -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
# The thread-safety gate (STXC F1; include/stxlib/thread_safety.hpp): under
# Clang every STXlib target is analysed, and an access to guarded data
# without its lock, or a lock taken and not released, fails the build.
# -Wthread-safety-beta is left out (its checks change between releases).
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(stxlib_thread_safety_default ON)
else()
    set(stxlib_thread_safety_default OFF)
endif()
option(STXLIB_THREAD_SAFETY "Compile with Clang's thread-safety analysis as errors" ${stxlib_thread_safety_default})
if(STXLIB_THREAD_SAFETY)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "STXLIB_THREAD_SAFETY needs Clang (the analysis is Clang's)")
    endif()
    list(APPEND stxlib_warnings -Wthread-safety -Werror=thread-safety)
endif()
# The lifetime gate (roadmap item 12): under Clang a view or reference kept
# past the life of what it borrows, as far as the compiler can see it (a
# temporary passed to an STXLIB_LIFETIMEBOUND parameter, a returned address
# of a local, a view member bound to a temporary), fails the build;
# tools/check_lifetimebound.py holds every view-returning function to its
# annotation.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    list(APPEND stxlib_warnings -Werror=dangling)
endif()
# The floating-point discipline (house style "Floating point", rule 1;
# planning/stages/A1-float-discipline.md, F1 = 1, 2026-11-13): no
# contraction and no fast-math in any STXlib target, libraries and tests
# alike. A directory option, so it reaches every target defined here and
# never a consumer's own code: consumers keep fused arithmetic. -fno-fast-math
# turns math-errno back on for GNU and MinGW targets, which leaves a C
# library call (to set errno) behind std::sqrt; nothing of ours reads errno
# after arithmetic, hence -fno-math-errno after it. The check at the end of
# this file refuses a target without these, or any flag that undoes them.
set(stxlib_fp_options -ffp-contract=off -fno-fast-math -fno-math-errno)
add_compile_options(${stxlib_fp_options})
# Stack canaries (the integrity study STACK_CANARY.md, extended with the
# owner's leave, 2026-12-19): -fstack-protector-strong on every target
# defined here, every OS, as GUI.Forms gives its own targets
# (cmake/Hardening.cmake). Without it macOS took clang's plain
# -fstack-protector and Linux and FreeBSD none, though STXlib's host zone,
# its Windows libc and the C ABI entry frames are where a foreign writer
# meets our stack. The MSVC target checks the cookie (__security_check_cookie);
# the Windows startup shim keeps -fno-stack-protector, after this option on
# its targets, because it sets that cookie (src/hosted/windows_msvc_startup).
# A directory option for C and C++ only, so never a consumer's own code.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:-fstack-protector-strong>)
endif()
# The exact floating-point primitives' range checks (src/core/float_exact.hpp)
# in Debug builds, for every target alike, so no build mixes checked and
# unchecked copies of those inline functions.
add_compile_definitions($<$<CONFIG:Debug>:STXLIB_FLOAT_CHECKS>)
# One printf for every translation unit on MinGW (audit C, C-9/C10).
# mingw-w64's _mingw.h (v14.0.0, mingw-w64-headers/crt/_mingw.h.in:442-454)
# switches a translation unit to MinGW's own printf family whenever it
# defines _POSIX, _POSIX_SOURCE, _POSIX_C_SOURCE, _ISOC99_SOURCE,
# _XOPEN_SOURCE, _GNU_SOURCE or _SVID_SOURCE (and, for C++ alone, against an
# msvcrt older than the UCRT, :233-234), so the same source could format
# through two implementations in one program. Defining the macro as 0 keeps
# every STXlib unit on the UCRT's printf; STXlib's own text never goes
# through printf (numeric_text), so this governs only test and tool output
# and the C runtime's own uses. Consumers are advised to do the same.
if(MINGW)
    add_compile_definitions(__USE_MINGW_ANSI_STDIO=0)
endif()
# Unstable order made visible (R4; audit B, 3.16, the sort rule): with
# libc++, _LIBCPP_DEBUG_RANDOMIZE_UNSPECIFIED_STABILITY shuffles ranges
# around std::sort, std::nth_element and std::partial_sort, where the
# standard leaves the order of equivalent elements open
# (libcxx/include/__debug_utils/randomize_range.h; libc++ 15 and later;
# the shuffle is skipped in constant evaluation), so code that relies on the order of equal elements
# fails a test instead of passing on one library and not another. The seed
# is the address of a static (libcxx/include/__algorithm/shuffle.h), so it
# varies per run under address randomisation; STXLIB_UNSTABLE_ORDER_SEED
# fixes it to reproduce a failure. A directory definition, so the library
# and the tests that link it see the same inline algorithms. Test builds
# with libc++ only; libstdc++ has no such switch.
set(stxlib_randomize_default OFF)
if(STXLIB_TESTS)
    check_cxx_source_compiles("
        #include <version>
        #if !defined(_LIBCPP_VERSION) || _LIBCPP_VERSION < 15000
        #error not libc++ 15 or later
        #endif
        int main() { return 0; }" STXLIB_STANDARD_LIBRARY_IS_LIBCXX)
    # Not under STXLIB_INTEGER_CHECKS: libc++'s shuffle steps a linear
    # congruential generator modulo 2^64 (__algorithm/shuffle.h), which the
    # integer sanitizer halts on; the other test builds shuffle.
    if(STXLIB_STANDARD_LIBRARY_IS_LIBCXX AND NOT STXLIB_INTEGER_CHECKS)
        set(stxlib_randomize_default ON)
    endif()
endif()
option(STXLIB_RANDOMIZE_UNSTABLE_ORDER "Shuffle equal elements in unstable sorts (libc++ test builds)"
    ${stxlib_randomize_default})
set(STXLIB_UNSTABLE_ORDER_SEED "" CACHE STRING "A fixed seed for STXLIB_RANDOMIZE_UNSTABLE_ORDER (empty: per run)")
if(STXLIB_RANDOMIZE_UNSTABLE_ORDER)
    add_compile_definitions(_LIBCPP_DEBUG_RANDOMIZE_UNSPECIFIED_STABILITY)
    if(NOT STXLIB_UNSTABLE_ORDER_SEED STREQUAL "")
        add_compile_definitions(_LIBCPP_DEBUG_RANDOMIZE_UNSPECIFIED_STABILITY_SEED=${STXLIB_UNSTABLE_ORDER_SEED})
    endif()
endif()

# ---- exceptions -------------------------------------------------------------
# STXlib's own code never uses exceptions; STXLIB_EXCEPTIONS says whether its
# consumers may. ON (the default) builds the exception recorder with
# exceptions, so a gate instantiated in a consumer built with them records
# what it catches. OFF is for a process with no exceptions anywhere (the
# appliance's supervisor and PID 1, an application built without them;
# shape B of notes planning/stages/A3-no-exceptions.md): every target defined
# here, tests included, is built with -fno-exceptions; the recorder keeps
# only the recent-failure accessors; the C++ runtime's exception-type query
# is left out; and gate.hpp refuses a consumer translation unit that has
# exceptions (STXLIB_NO_EXCEPTION_RECORDER). Tests that throw are not built.
# Checked at configure time (stxlib_check_exception_flags, end of file) and
# on the objects (the ctest stxlib_no_exception_symbols).
option(STXLIB_EXCEPTIONS "Build the exception recorder, for consumers built with exceptions" ON)
if(NOT STXLIB_EXCEPTIONS)
    add_compile_options(-fno-exceptions)
endif()
message(STATUS "STXlib exception recorder: ${STXLIB_EXCEPTIONS}")

# ---- frame records on Windows arm64 ------------------------------------------
# The Windows arm64 ABI requires every function to keep the x29 frame-record
# chain, for fast stack walks, but Clang omits frame pointers on Windows
# arm64 (as on x64, it counts on the unwind data). Built that way, the
# capture_stack_trace walk (RtlCaptureStackBackTrace,
# src/hosted/windows/trace_windows.cpp) skipped every STXlib and program
# frame and returned only ntdll's RtlUserThreadStart, the frame record the
# thread's start left in x29 (windows-11-arm, stxlib run 47604473048:
# images_tests' "captured >= 2"), which is what a frame-chain walk gives when
# no frame above it keeps a record. So every target defined here keeps frame
# pointers there; a consumer wanting its own frames in a trace builds with the
# same flag. The processor is asked of the compiler: cmake may run emulated
# as x64 there.
if(WIN32)
    check_cxx_source_compiles("
        #if !defined(__aarch64__) && !defined(_M_ARM64)
        #error not arm64
        #endif
        int main() { return 0; }" STXLIB_TARGET_IS_WINDOWS_ARM64)
    if(STXLIB_TARGET_IS_WINDOWS_ARM64)
        add_compile_options(-fno-omit-frame-pointer)
    endif()
endif()

# ---- outline-atomics helpers --------------------------------------------------
# Linux and FreeBSD aarch64 only: the compilers turn every atomic
# read-modify-write into a call to an __aarch64_* helper, which STXlib
# defines itself (src/hosted/elf/outline_atomics_aarch64.cpp,
# src/hosted/outline_atomics_backend.hpp; owner, 2026-11-22) instead of
# taking the toolchain runtime's, which asks the C library's getauxval.
# The helpers are hidden, like the toolchain's, so each module needs its own
# copy: each STXlib library carries the helpers' object, which puts one copy in a
# shared stxlib_state and one in every module that links STXlib, ahead of
# the runtime library the compiler driver appends. All helpers are one
# object, so the first reference takes them all. The condition matches the
# source's STXLIB_OUTLINE_ATOMICS.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$" AND STXLIB_HOST_FAMILY MATCHES "^(glibc|musl|freebsd)$")
    set(stxlib_outline_atomics ON)
    # An object library, compiled into each of STXlib's libraries below (and
    # into the tests that name it), so an installed STXlib exports no target
    # of its own for it (stx's stxlibTargets, 2026-11-23: install(EXPORT)
    # refused stxlib_state's link to a target in no export set).
    add_library(stxlib_outline_atomics OBJECT src/hosted/elf/outline_atomics_aarch64.cpp)
    target_include_directories(stxlib_outline_atomics PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_features(stxlib_outline_atomics PRIVATE cxx_std_20)
    target_compile_options(stxlib_outline_atomics PRIVATE ${stxlib_warnings} -fno-exceptions)
    set_target_properties(stxlib_outline_atomics PROPERTIES POSITION_INDEPENDENT_CODE ON)
else()
    set(stxlib_outline_atomics OFF)
endif()
message(STATUS "STXlib outline-atomics helpers: ${stxlib_outline_atomics}")

# ---- stxlib_state -----------------------------------------------------------
# The one owner of STXlib's per-thread and per-process state
# (src/state/state.hpp): the shadow stack, the pending capture, the shadow
# and recent records, the sequence counters, the open trampoline invocations
# and the fail-fast reporter. Every module that links stxlib::boundary
# statically reaches it through two exported accessors, so a frame opened
# in one shared library and a gate in another work on one stack. Shared by
# default; OFF only for a consumer that is a single module with no shared
# library of its own that links STXlib.
#
# Since layout 5 it also owns the allocator (src/state/allocator.cpp), so a
# block from stxlib::memory in one module may be released in another.
# Emscripten: a program is one wasm module (STXlib's family asks for no
# dynamic linking; src/hosted/emscripten/images_emscripten.cpp), so the
# state is static there and a shared one is refused.
if(STXLIB_HOST_FAMILY STREQUAL "emscripten")
    set(stxlib_state_shared_default OFF)
else()
    set(stxlib_state_shared_default ON)
endif()
option(STXLIB_STATE_SHARED "Build stxlib_state as a shared library (required when STXlib is in more than one module)"
    ${stxlib_state_shared_default})
if(STXLIB_HOST_FAMILY STREQUAL "emscripten" AND STXLIB_STATE_SHARED)
    message(FATAL_ERROR "STXLIB_STATE_SHARED is not available for Emscripten: the program is one wasm module")
endif()
# A state private to the one module that links it (include/stxlib/
# module_release.hpp): a guest module inside another program (GUI.Forms'
# GUIForms::Guest), which keeps its own copy beside any other STXlib in the
# process, of any version, shares it with none (owner ruling A, 2026-12-21:
# "private. always private."), runs no ManagedThread (ruling B) and gives
# everything back at its unload. Static, with hidden accessors; the host
# backend keeps its tags, whose registry names every block the unload
# releases. Not for Emscripten (one module) or the fixed-region backend.
option(STXLIB_STATE_PRIVATE "STXlib's state private to its one module (a guest inside another program): hidden, no ManagedThread, released at unload" OFF)
if(STXLIB_STATE_PRIVATE)
    if(STXLIB_STATE_SHARED)
        message(FATAL_ERROR "STXLIB_STATE_PRIVATE needs STXLIB_STATE_SHARED=OFF: a private state is static in its module")
    endif()
    if(STXLIB_HOST_FAMILY STREQUAL "emscripten")
        message(FATAL_ERROR "STXLIB_STATE_PRIVATE is not available for Emscripten: the program is one wasm module")
    endif()
endif()
# The allocator's backend (include/stxlib/memory.hpp).
# - stx_minmallocpp, the default: STXlib's own allocator
#   (src/state/stx_minmallocpp), inspired by and derived from mimalloc v3,
#   with many features of its own (the owner, 2026-11-15; the default by
#   the owner's decision of the same day, notes
#   decisions/2026-11-15-stx-minmallocpp.md).
#   proofs/REPORT.md says what of it is proved, tested and measured.
# - host: the host's C library (src/state/allocator.cpp). Sanitizers track
#   the host allocator only, so a build with sanitizers or the integer
#   checks defaults to it (their reports then name STXlib's own blocks).
# The C mimalloc that was a third backend is gone (the owner, 2026-11-15;
# notes decisions/2026-11-15-gui-forms-priority.md).
# Emscripten: stx_minmallocpp is the default there too, with 16 MiB regions
# for 32-bit addresses (src/state/stx_minmallocpp/layout.hpp), its address
# space taken from the break (src/hosted/emscripten/
# minmallocpp_os_emscripten.cpp), and malloc, Emscripten's runtime's heap
# and operator new its own (malloc_emscripten.cpp, MALLOC=none); host
# (Emscripten's malloc, dlmalloc, src/settings.js MALLOC at emscripten
# 6.0.13) is admitted.
if(stxlib_sanitized)
    set(stxlib_allocator_default host)
else()
    set(stxlib_allocator_default stx_minmallocpp)
endif()
set(STXLIB_ALLOCATOR ${stxlib_allocator_default} CACHE STRING "STXlib allocator backend: stx_minmallocpp or host")
set_property(CACHE STXLIB_ALLOCATOR PROPERTY STRINGS stx_minmallocpp host)
if(NOT STXLIB_ALLOCATOR MATCHES "^(host|stx_minmallocpp)$")
    message(FATAL_ERROR "STXLIB_ALLOCATOR must be stx_minmallocpp or host")
endif()
message(STATUS "STXlib allocator backend: ${STXLIB_ALLOCATOR}")
# With the host backend the ownership check exists only with the tags, so
# AUTO turns them on whenever that backend is chosen, in every
# configuration: a double or foreign release is refused whichever backend
# a build has (stx_minmallocpp refuses one itself in every build; security
# audit 2026-11-15, A-stxlib-include-01-F11; notes
# decisions/2026-11-15-boundary-sideloading.md, consistency within). OFF
# still turns them off.
if(STXLIB_ALLOCATOR STREQUAL "host" AND STXLIB_ALLOCATION_TAGS STREQUAL "AUTO")
    set(stxlib_tags_on "1")
endif()
if(STXLIB_STATE_PRIVATE AND STXLIB_ALLOCATOR STREQUAL "host" AND NOT stxlib_tags_on)
    message(FATAL_ERROR "STXLIB_STATE_PRIVATE over the host backend needs the allocation tags: the unload releases the blocks their registry names")
endif()
# The fixed-region backend (STXC G1; src/hosted/fixed_region/
# minmallocpp_os_fixed.cpp): every allocation from one block sized at build
# time, the allocator refusing once it is full. OFF keeps the host's address
# space. static: the block in the image's static storage; main: given by
# the program from main's frame (stxlib/fixed_region.hpp) before its first
# allocation; reserved: one host reservation at start-up, never another.
# static and main need regions of at most 64 MiB (32-bit and wasm32 today);
# reserved works everywhere but Emscripten.
set(STXLIB_MINMALLOCPP_FIXED_REGION OFF CACHE STRING "stx_minmallocpp fixed-region backend: OFF, static, main or reserved")
set_property(CACHE STXLIB_MINMALLOCPP_FIXED_REGION PROPERTY STRINGS OFF static main reserved)
set(STXLIB_MINMALLOCPP_FIXED_BYTES 268435456 CACHE STRING "The fixed region's size in bytes (a multiple of 4096)")
# The fixed region's growable area (minmallocpp_os_fixed.cpp, "The growable
# area"; include/stxlib/growable_block.hpp): address space of its own for
# growable blocks, after the heap's, so the heap cannot fragment it. Its
# commits count against STXLIB_MINMALLOCPP_FIXED_BYTES. 0: none, and
# growable blocks share the heap's address space.
set(STXLIB_MINMALLOCPP_FIXED_GROWABLE_BYTES 0 CACHE STRING
    "The fixed region's growable area in bytes (a multiple of 4096; 0 for none)")
if(NOT STXLIB_MINMALLOCPP_FIXED_REGION MATCHES "^(OFF|static|main|reserved)$")
    message(FATAL_ERROR "STXLIB_MINMALLOCPP_FIXED_REGION must be OFF, static, main or reserved")
endif()
if(NOT STXLIB_MINMALLOCPP_FIXED_BYTES MATCHES "^[0-9]+$")
    message(FATAL_ERROR "STXLIB_MINMALLOCPP_FIXED_BYTES must be a decimal byte count")
endif()
if(NOT STXLIB_MINMALLOCPP_FIXED_GROWABLE_BYTES MATCHES "^[0-9]+$")
    message(FATAL_ERROR "STXLIB_MINMALLOCPP_FIXED_GROWABLE_BYTES must be a decimal byte count")
endif()
set(stxlib_fixed_region_definitions)
if(NOT STXLIB_MINMALLOCPP_FIXED_REGION STREQUAL "OFF")
    if(NOT STXLIB_ALLOCATOR STREQUAL "stx_minmallocpp")
        message(FATAL_ERROR "STXLIB_MINMALLOCPP_FIXED_REGION needs STXLIB_ALLOCATOR=stx_minmallocpp")
    endif()
    if(STXLIB_MINMALLOCPP_FIXED_REGION STREQUAL "reserved" AND STXLIB_HOST_FAMILY STREQUAL "emscripten")
        message(FATAL_ERROR "STXLIB_MINMALLOCPP_FIXED_REGION=reserved has no host reservation on Emscripten; use static")
    endif()
    set(stxlib_fixed_region_placement 0)
    if(STXLIB_MINMALLOCPP_FIXED_REGION STREQUAL "main")
        set(stxlib_fixed_region_placement 1)
    elseif(STXLIB_MINMALLOCPP_FIXED_REGION STREQUAL "reserved")
        set(stxlib_fixed_region_placement 2)
    endif()
    set(stxlib_fixed_region_definitions STXLIB_MINMALLOCPP_FIXED_REGION=1
        STXLIB_MINMALLOCPP_FIXED_PLACEMENT=${stxlib_fixed_region_placement}
        STXLIB_MINMALLOCPP_FIXED_BYTES=${STXLIB_MINMALLOCPP_FIXED_BYTES}ULL
        STXLIB_MINMALLOCPP_FIXED_GROWABLE_BYTES=${STXLIB_MINMALLOCPP_FIXED_GROWABLE_BYTES}ULL)
    message(STATUS "STXlib allocator: fixed region, ${STXLIB_MINMALLOCPP_FIXED_REGION}, ${STXLIB_MINMALLOCPP_FIXED_BYTES} bytes")
endif()
if(STXLIB_ALLOCATOR STREQUAL "stx_minmallocpp")
    # Its own allocator calls replace src/state/allocator.cpp: it needs no
    # tag header and no registry (src/state/stx_minmallocpp/state_calls.cpp).
    # Its host layer is the one file per family under src/hosted.
    set(STXLIB_STATE_SOURCES
        src/state/state.cpp
        src/state/space_usage.cpp
        src/state/stx_minmallocpp/state_calls.cpp
        src/state/stx_minmallocpp/allocator.cpp
        src/state/stx_minmallocpp/heap.cpp
        src/state/stx_minmallocpp/region.cpp)
    if(WIN32)
        list(APPEND STXLIB_STATE_SOURCES src/hosted/windows/minmallocpp_os_windows.cpp)
    else()
        list(APPEND STXLIB_STATE_SOURCES src/hosted/posix/minmallocpp_os_posix.cpp)
    endif()
    # Emscripten: the POSIX layer's page size, yield, stop and thread-exit
    # hook, with its address space over linear memory. The fixed region
    # replaces either address space with its block.
    if(NOT STXLIB_MINMALLOCPP_FIXED_REGION STREQUAL "OFF")
        list(APPEND STXLIB_STATE_SOURCES src/hosted/fixed_region/minmallocpp_os_fixed.cpp)
    elseif(STXLIB_HOST_FAMILY STREQUAL "emscripten")
        list(APPEND STXLIB_STATE_SOURCES src/hosted/emscripten/minmallocpp_os_emscripten.cpp)
    endif()
    # Emscripten: the C heap, Emscripten's runtime's heap, the break and
    # operator new and delete are stx_minmallocpp's (malloc_emscripten.cpp,
    # new_delete_emscripten.cpp; our allocator inside the membrane, the
    # owner 2026-12-15), and every program linking stxlib_state links with
    # MALLOC=none (below), so no web program has a second heap. The new and
    # delete file once per function, each its own archive member, as on
    # Windows (src/hosted/windows/msvc_runtime/CMakeLists.txt).
    set(stxlib_web_own_malloc OFF)
    if(STXLIB_HOST_FAMILY STREQUAL "emscripten")
        set(stxlib_web_own_malloc ON)
        list(APPEND STXLIB_STATE_SOURCES src/hosted/emscripten/malloc_emscripten.cpp)
        set(stxlib_web_new_delete_parts)
        foreach(part RANGE 19)
            set(part_source "${CMAKE_CURRENT_BINARY_DIR}/web_new_delete_part_${part}.cpp")
            set(part_text "#define STXLIB_NEW_DELETE_PART ${part}\n#include \"${CMAKE_CURRENT_SOURCE_DIR}/src/hosted/emscripten/new_delete_emscripten.cpp\"\n")
            if(EXISTS "${part_source}")
                file(READ "${part_source}" part_old)
            else()
                set(part_old "")
            endif()
            if(NOT part_old STREQUAL part_text)
                file(WRITE "${part_source}" "${part_text}")
            endif()
            list(APPEND stxlib_web_new_delete_parts "${part_source}")
        endforeach()
        # The C++ runtime's allocation functions: exceptions in every
        # configuration (STXLIB_CXX_RUNTIME_ALLOCATION_SOURCES, above), as
        # Windows builds its new_delete.cpp parts.
        set_source_files_properties(${stxlib_web_new_delete_parts} PROPERTIES COMPILE_OPTIONS -fexceptions)
        list(APPEND STXLIB_CXX_RUNTIME_ALLOCATION_SOURCES ${stxlib_web_new_delete_parts})
        list(APPEND STXLIB_STATE_SOURCES ${stxlib_web_new_delete_parts})
    endif()
else()
    # The host backend's growable blocks take their address space from the
    # host's mapping calls (hosted/space_backend.hpp).
    set(STXLIB_STATE_SOURCES src/state/state.cpp src/state/allocator.cpp src/state/space_usage.cpp)
    if(WIN32)
        list(APPEND STXLIB_STATE_SOURCES src/hosted/windows/space_windows.cpp)
    else()
        list(APPEND STXLIB_STATE_SOURCES src/hosted/posix/space_posix.cpp)
    endif()
endif()
# The thread-exit hook that releases each thread's block (layout 10; notes
# planning/stages/E-thread-records.md) lives with the state it releases,
# whatever the backend.
# So does the stack-bounds query that fills each thread's anchor (layout 12;
# hosted/stack_bounds_backend.hpp).
if(WIN32)
    list(APPEND STXLIB_STATE_SOURCES
        src/hosted/windows/thread_exit_windows.cpp
        src/hosted/windows/stack_bounds_windows.cpp)
else()
    list(APPEND STXLIB_STATE_SOURCES
        src/hosted/posix/thread_exit_posix.cpp
        src/hosted/posix/stack_bounds_posix.cpp)
endif()
# STXlib's own exception runtime (src/hosted/exceptions/README.md) in place
# of libc++abi's exception members and libunwind, on the hosts it is written
# for, where the toolchain links the C++ runtime from static archives
# (GUI_FORMS_STATIC_CXX_RUNTIME, set by the toolchain file and by nothing
# else): only there can an archive member be left out of a link. In
# stxlib_state, because the thread's exceptions are its state and every
# module that shares it shares the runtime. Windows' form is in
# src/hosted/windows/msvc_runtime.
set(stxlib_own_exceptions OFF)
set(stxlib_exception_arch "")
if(STXLIB_HOST_FAMILY STREQUAL "macos")
    set(stxlib_exception_processor "${CMAKE_OSX_ARCHITECTURES}")
    if(stxlib_exception_processor STREQUAL "")
        set(stxlib_exception_processor "${CMAKE_SYSTEM_PROCESSOR}")
    endif()
    if(stxlib_exception_processor STREQUAL "arm64")
        set(stxlib_exception_arch arm64)
    endif()
elseif(STXLIB_HOST_FAMILY MATCHES "^(glibc|musl)$")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
        set(stxlib_exception_arch arm64)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
        set(stxlib_exception_arch x64)
    endif()
endif()
if(STXLIB_EXCEPTIONS AND GUI_FORMS_STATIC_CXX_RUNTIME AND NOT stxlib_exception_arch STREQUAL "")
    set(stxlib_own_exceptions ON)
    if(CMAKE_CXX_COMPILER_TARGET AND NOT CMAKE_ASM_COMPILER_TARGET)
        set(CMAKE_ASM_COMPILER_TARGET "${CMAKE_CXX_COMPILER_TARGET}")
    endif()
    enable_language(ASM)
    list(APPEND STXLIB_STATE_SOURCES
        src/hosted/exceptions/catch_table.cpp
        src/hosted/exceptions/core.cpp
        src/hosted/exceptions/dwarf_frames.cpp
        src/hosted/exceptions/entries_${stxlib_exception_arch}.S
        src/hosted/exceptions/guarded.cpp
        src/hosted/exceptions/host_posix.cpp
        src/hosted/exceptions/outside_walk.cpp
        src/hosted/exceptions/symbols_itanium.cpp
        src/hosted/exceptions/types_itanium.cpp)
    if(STXLIB_HOST_FAMILY STREQUAL "macos")
        list(APPEND STXLIB_STATE_SOURCES src/hosted/exceptions/frames_macos.cpp)
    else()
        list(APPEND STXLIB_STATE_SOURCES src/hosted/exceptions/frames_elf.cpp)
    endif()
    # Its calls of code that may not throw are guarded by its one file built
    # with exceptions.
    list(APPEND STXLIB_EXCEPTION_RECORDER src/hosted/exceptions/guarded.cpp)
    # The target's C++ options mean nothing to the assembler.
    set_source_files_properties(src/hosted/exceptions/entries_${stxlib_exception_arch}.S PROPERTIES
        COMPILE_OPTIONS -Wno-unused-command-line-argument)
endif()
message(STATUS "STXlib's own exception runtime: ${stxlib_own_exceptions}")

# Function tracing (src/hosted/trace/engine.hpp), where the compiler has the
# pass that branches to it. The engine is in stxlib_state, one for the
# program; the entries and the word each function tests are in
# stxlib_boundary, a private copy in every module. A target whose functions
# are to be traced adds -fstx-trace itself and links stxlib_boundary, whose
# STXLIB_FUNCTION_TRACE says whether it holds the runtime. stxlib_state is
# never traced: the engine stands on it.
include(CheckCXXCompilerFlag)
check_cxx_compiler_flag(-fstx-trace STXLIB_COMPILER_TRACES)
set(stxlib_trace_arch "")
if(CMAKE_OSX_ARCHITECTURES)
    set(stxlib_trace_processor "${CMAKE_OSX_ARCHITECTURES}")
else()
    set(stxlib_trace_processor "${CMAKE_SYSTEM_PROCESSOR}")
endif()
if(stxlib_trace_processor MATCHES "^(aarch64|arm64|ARM64)$")
    set(stxlib_trace_arch arm64)
elseif(stxlib_trace_processor MATCHES "^(x86_64|amd64|AMD64)$")
    set(stxlib_trace_arch x64)
endif()
if(STXLIB_COMPILER_TRACES AND NOT stxlib_trace_arch STREQUAL "")
    set(stxlib_function_trace ON)
    if(CMAKE_CXX_COMPILER_TARGET AND NOT CMAKE_ASM_COMPILER_TARGET)
        set(CMAKE_ASM_COMPILER_TARGET "${CMAKE_CXX_COMPILER_TARGET}")
    endif()
    enable_language(ASM)
    list(APPEND STXLIB_STATE_SOURCES src/hosted/trace/engine.cpp src/hosted/trace/modules.cpp)
    # The engine runs with the traced program's vector registers in use, and
    # none of these files is ever traced itself.
    set_source_files_properties(src/hosted/trace/engine.cpp PROPERTIES
        COMPILE_OPTIONS "-mgeneral-regs-only;-fno-stx-trace")
    set_source_files_properties(src/hosted/trace/modules.cpp src/hosted/trace/module.cpp PROPERTIES
        COMPILE_OPTIONS -fno-stx-trace)
    set_source_files_properties(src/hosted/trace/entries_${stxlib_trace_arch}.S PROPERTIES
        COMPILE_OPTIONS -Wno-unused-command-line-argument)
else()
    set(stxlib_function_trace OFF)
    list(APPEND STXLIB_STATE_SOURCES src/hosted/trace/untraced.cpp)
endif()
message(STATUS "STXlib's function tracing: ${stxlib_function_trace}")
set(stxlib_traced "")
set(stxlib_untraced "")
if(stxlib_function_trace)
    set(stxlib_traced $<$<COMPILE_LANGUAGE:CXX>:-fstx-trace>)
    set(stxlib_untraced $<$<COMPILE_LANGUAGE:CXX>:-fno-stx-trace>)
endif()

if(STXLIB_STATE_SHARED)
    add_library(stxlib_state SHARED ${STXLIB_STATE_SOURCES})
    target_compile_definitions(stxlib_state PUBLIC STXLIB_STATE_SHARED)
else()
    add_library(stxlib_state STATIC ${STXLIB_STATE_SOURCES})
endif()
add_library(stxlib::state ALIAS stxlib_state)
if(STXLIB_STATE_PRIVATE)
    if(NOT STXLIB_MINMALLOCPP_FIXED_REGION STREQUAL "OFF")
        message(FATAL_ERROR "STXLIB_STATE_PRIVATE is not available with the fixed-region backend")
    endif()
    target_compile_definitions(stxlib_state PUBLIC STXLIB_STATE_PRIVATE)
endif()
if(stxlib_fixed_region_definitions)
    target_compile_definitions(stxlib_state PUBLIC ${stxlib_fixed_region_definitions})
endif()
if(stxlib_outline_atomics)
    target_sources(stxlib_state PRIVATE $<TARGET_OBJECTS:stxlib_outline_atomics>)
endif()
target_include_directories(stxlib_state
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
# STXlib's math.h (src/hosted/c_library/include/math.h), the one every target
# uses: it reaches the host's math.h through #include_next and adds the
# constants every target shares. A system directory ahead of the C
# library's, for STXlib and every consumer of it.
target_include_directories(stxlib_state SYSTEM BEFORE
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/hosted/c_library/include>)
target_compile_features(stxlib_state PUBLIC cxx_std_20)
# STXLIB_SHADOW as the boundary has it: the thread state's layout depends on
# the build type (state.hpp, layout 9), and the layout key refuses a mix.
# STXLIB_STATE_BUILDING (state.hpp's dllexport on Windows) only for the
# shared library: a static archive is private to the one module that links
# it, and an export directive in its objects would export the accessors
# from that module whatever its .def lists (stxlib_state_static_no_exports
# below checks the objects).
target_compile_definitions(stxlib_state PRIVATE
    $<$<BOOL:${STXLIB_STATE_SHARED}>:STXLIB_STATE_BUILDING>
    $<$<BOOL:${stxlib_shadow_on}>:STXLIB_SHADOW>
    $<$<BOOL:${stxlib_tags_on}>:STXLIB_ALLOCATION_TAGS>)
target_compile_options(stxlib_state PRIVATE ${stxlib_warnings} -fno-exceptions ${stxlib_untraced})
target_link_libraries(stxlib_state PRIVATE Threads::Threads)
if(stxlib_own_exceptions)
    target_compile_definitions(stxlib_state PRIVATE STXLIB_STATIC_CXX_RUNTIME)
    # A function of ours without an unwind record stops an exception that
    # reaches it, and clang leaves them out of -fno-exceptions code on Apple.
    # The synchronous form there: a record that follows each epilogue has no
    # compact encoding.
    if(APPLE)
        set(stxlib_unwind_tables -funwind-tables)
    else()
        set(stxlib_unwind_tables -fasynchronous-unwind-tables)
    endif()
    target_compile_options(stxlib_state PUBLIC $<$<NOT:$<COMPILE_LANGUAGE:ASM>>:${stxlib_unwind_tables}>)
    target_link_libraries(stxlib_state PUBLIC ${CMAKE_DL_LIBS})
    if(STXLIB_STATE_SHARED AND NOT APPLE)
        # Under a version of their own, so that another C++ runtime's library
        # in the process never binds to them.
        target_link_options(stxlib_state PRIVATE
            "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/hosted/exceptions/exports.map")
    endif()
endif()
# Never unloaded under a thread whose block it holds (thread_exit_windows.cpp
# pins the DLL the same way).
if(STXLIB_STATE_SHARED AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(stxlib_state PRIVATE "LINKER:-z,nodelete")
endif()
set_target_properties(stxlib_state PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    POSITION_INDEPENDENT_CODE ON)
if(STXLIB_ALLOCATOR STREQUAL "stx_minmallocpp" AND NOT WIN32)
    # The thread-exit hook is a pthread key (minmallocpp_os_posix.cpp).
    target_link_libraries(stxlib_state PRIVATE Threads::Threads)
endif()

# Calls between a shared library's own exported functions bind directly
# (docs/building.md). On ELF (Linux, FreeBSD, Haiku) a function of default
# visibility in position-independent code may be interposed by a definition
# earlier in the lookup order, so the compiler must call it through the PLT
# and may not inline it into its callers in the library;
# -fno-semantic-interposition lets it assume the library's own definition.
# Mach-O and PE bind them directly already. Interposing STXlib's symbols is
# unsupported. Static archives and programs need nothing: their calls bind
# at the final link.
include(CheckCXXCompilerFlag)
check_cxx_compiler_flag(-fno-semantic-interposition STXLIB_HAS_NO_SEMANTIC_INTERPOSITION)
function(stxlib_bind_exports_directly target)
    if(STXLIB_HAS_NO_SEMANTIC_INTERPOSITION AND CMAKE_SYSTEM_NAME MATCHES "^(Linux|FreeBSD|Haiku)$")
        target_compile_options(${target} PRIVATE
            "$<BUILD_INTERFACE:$<$<COMPILE_LANGUAGE:C,CXX>:-fno-semantic-interposition>>")
    endif()
endfunction()
if(STXLIB_STATE_SHARED)
    stxlib_bind_exports_directly(stxlib_state)
endif()

# ---- stxlib::boundary -------------------------------------------------------
set(STXLIB_BOUNDARY_SOURCES
    src/core/atomic_rules.cpp
    src/core/atomic_word.cpp
    src/core/capabilities.cpp
    src/core/channels.cpp
    src/core/children.cpp
    src/core/console.cpp
    src/core/desktop.cpp
    src/core/entropy.cpp
    src/core/environment.cpp
    src/core/error.cpp
    src/core/exception_shadow.cpp
    src/core/fail_fast.cpp
    src/core/files.cpp
    src/core/growable_block.cpp
    src/core/images.cpp
    src/core/io.cpp
    src/core/io_blocking.cpp
    src/core/known_directories.cpp
    src/core/library.cpp
    src/core/local_time.cpp
    src/core/managed_arena.cpp
    src/core/managed_thread.cpp
    src/core/memory.cpp
    src/core/optional_copy.cpp
    src/core/path.cpp
    src/core/pipes.cpp
    src/core/process.cpp
    src/core/process_info.cpp
    src/core/report.cpp
    src/core/require.cpp
    src/core/shadow_frames.cpp
    src/core/stack_trace.cpp
    src/core/surface.cpp
    src/core/surface_blit.cpp
    src/core/surface_input.cpp
    src/core/surface_keys.cpp
    src/core/text.cpp
    src/core/stop_token.cpp
    src/core/thread_pool.cpp
    src/core/threads.cpp
    src/core/tracing.cpp
    src/core/thread_records.cpp
    src/core/trampoline.cpp
    src/core/vocabulary.cpp
    src/core/transcode.cpp
    src/core/web.cpp
    src/core/zones.cpp
    src/hosted/c_library/c_library.cpp
    src/hosted/cxx_runtime/clocks.cpp
    src/hosted/cxx_runtime/current_exception.cpp)
# With STXlib's own MSVC runtime (cmake/windows-msvc-own.cmake) the
# recorder reads the current exception's type from it
# (src/hosted/cxx_runtime/current_exception.cpp).
if(GUI_FORMS_MSVC_RUNTIME STREQUAL "OWN")
    set_property(SOURCE src/hosted/cxx_runtime/current_exception.cpp src/core/managed_thread.cpp
        APPEND PROPERTY COMPILE_DEFINITIONS STXLIB_OWN_MSVC_RUNTIME)
endif()

# Interface modules per family. POSIX services shared by macOS, glibc, musl
# and FreeBSD live in src/hosted/posix/, with small host differences as
# #elif branches; a service that differs whole has a family directory
# (src/hosted/host.hpp): macos/, linux/ (glibc and musl), freebsd/, and
# elf/ (glibc, musl and FreeBSD).
set(STXLIB_HOSTED_POSIX_SOURCES
    src/hosted/posix/children_posix.cpp
    src/hosted/posix/clocks_posix.cpp
    src/hosted/posix/console_posix.cpp
    src/hosted/posix/desktop_posix.cpp
    src/hosted/posix/entropy_posix.cpp
    src/hosted/posix/environment_posix.cpp
    src/hosted/posix/events_posix.cpp
    src/hosted/posix/file_posix.cpp
    src/hosted/posix/home_posix.cpp
    src/hosted/posix/library_posix.cpp
    src/hosted/posix/local_time_posix.cpp
    src/hosted/posix/managed_thread_posix.cpp
    src/hosted/posix/pages_posix.cpp
    src/hosted/posix/pipes_posix.cpp
    src/hosted/posix/terminal_posix.cpp
    src/hosted/posix/threads_posix.cpp
    src/hosted/posix/trace_posix.cpp
    src/hosted/posix/wake_posix.cpp)
set(STXLIB_HOSTED_MACOS_SOURCES
    src/hosted/macos/atomic_wait_macos.cpp
    src/hosted/macos/image_regions_macos.cpp
    src/hosted/macos/process_macos.cpp
    src/hosted/macos/cache_macos.cpp)
set(STXLIB_HOSTED_LINUX_SOURCES
    src/hosted/elf/image_regions_elf.cpp
    src/hosted/linux/atomic_wait_linux.cpp
    src/hosted/linux/process_linux.cpp
    src/hosted/linux/cache_linux.cpp)
set(STXLIB_HOSTED_FREEBSD_SOURCES
    src/hosted/elf/image_regions_elf.cpp
    src/hosted/freebsd/atomic_wait_freebsd.cpp
    src/hosted/freebsd/process_freebsd.cpp
    src/hosted/freebsd/cache_freebsd.cpp)
# Haiku: the POSIX modules, the ELF image walk (dl_iterate_phdr is
# libbsd's), and haiku/ for the services Haiku provides its own way: the
# atomic wait (no futex in the public interface) and the process facts
# (areas, the team's main thread).
set(STXLIB_HOSTED_HAIKU_SOURCES
    src/hosted/elf/image_regions_elf.cpp
    src/hosted/haiku/atomic_wait_haiku.cpp
    src/hosted/haiku/process_haiku.cpp
    src/hosted/cache_default.cpp)
# Emscripten (owner decision 2026-11-15): the POSIX modules that hold on
# Emscripten's musl and file system, and emscripten/ for the services a page
# provides differently (clocks, traces, the wake channel, the zone name, the
# process, images) and its own (the runtime's thread facts, web storage).
# children_posix.cpp and desktop_posix.cpp are kept: they link (posix_spawn
# is Emscripten's stub answering ENOSYS, system/lib/libc/
# emscripten_libc_stubs.c:187-193 at 6.0.13) and fail at run time, behind
# capabilities that are false. One storage module per file system:
# STXLIB_EMSCRIPTEN_FILESYSTEM js (Emscripten's JavaScript file system:
# MEMFS and IDBFS) or wasmfs (WasmFS: memory and OPFS).
set(STXLIB_HOSTED_EMSCRIPTEN_POSIX_SOURCES
    src/hosted/posix/children_posix.cpp
    src/hosted/posix/console_posix.cpp
    src/hosted/posix/desktop_posix.cpp
    src/hosted/posix/entropy_posix.cpp
    src/hosted/posix/environment_posix.cpp
    src/hosted/posix/events_posix.cpp
    src/hosted/posix/file_posix.cpp
    src/hosted/posix/home_posix.cpp
    src/hosted/posix/pages_posix.cpp
    src/hosted/posix/terminal_posix.cpp
    src/hosted/posix/threads_posix.cpp)
set(STXLIB_HOSTED_EMSCRIPTEN_SOURCES
    src/hosted/emscripten/atomic_wait_emscripten.cpp
    src/hosted/emscripten/clocks_emscripten.cpp
    src/hosted/emscripten/images_emscripten.cpp
    src/hosted/emscripten/local_time_emscripten.cpp
    src/hosted/emscripten/managed_thread_emscripten.cpp
    src/hosted/emscripten/pipes_emscripten.cpp
    src/hosted/emscripten/process_emscripten.cpp
    src/hosted/emscripten/runtime_emscripten.cpp
    src/hosted/emscripten/trace_emscripten.cpp
    src/hosted/emscripten/wake_emscripten.cpp
    src/hosted/cache_default.cpp)
set(STXLIB_EMSCRIPTEN_FILESYSTEM js CACHE STRING "Emscripten file system: js (MEMFS and IDBFS) or wasmfs (memory and OPFS)")
set_property(CACHE STXLIB_EMSCRIPTEN_FILESYSTEM PROPERTY STRINGS js wasmfs)
if(NOT STXLIB_EMSCRIPTEN_FILESYSTEM MATCHES "^(js|wasmfs)$")
    message(FATAL_ERROR "STXLIB_EMSCRIPTEN_FILESYSTEM must be js or wasmfs")
endif()
# The pthread pool's size, which STXlib links with and reports
# (threads.hpp, thread_pool_limit); the one count of Web Workers the
# browser makes at start (src/settings.js, PTHREAD_POOL_SIZE).
set(STXLIB_EMSCRIPTEN_POOL_SIZE 8 CACHE STRING "Emscripten pthread pool size (Web Workers made at start)")
option(STXLIB_EMSCRIPTEN_THREADS "Emscripten: threads as Web Workers over shared memory (-pthread); OFF builds for one thread" ON)
if(NOT STXLIB_EMSCRIPTEN_POOL_SIZE MATCHES "^[0-9]+$")
    message(FATAL_ERROR "STXLIB_EMSCRIPTEN_POOL_SIZE must be a decimal count")
endif()
# EXIT_RUNTIME: without it, main's return and exit leave the runtime alive
# and their status unreported (src/settings.js, EXIT_RUNTIME's comment), so
# test builds need it on; a page keeps it off unless it wants exit tasks.
option(STXLIB_EMSCRIPTEN_EXIT_RUNTIME "Emscripten: link with EXIT_RUNTIME, so exit runs atexit handlers (exit_tasks)"
    ${STXLIB_TESTS})
if(STXLIB_HOST_FAMILY STREQUAL "emscripten" AND STXLIB_TESTS AND NOT STXLIB_EMSCRIPTEN_EXIT_RUNTIME)
    message(FATAL_ERROR "STXLIB_TESTS on Emscripten needs STXLIB_EMSCRIPTEN_EXIT_RUNTIME=ON: without it a test's status is lost")
endif()
if(STXLIB_EMSCRIPTEN_FILESYSTEM STREQUAL "wasmfs")
    list(APPEND STXLIB_HOSTED_EMSCRIPTEN_SOURCES src/hosted/emscripten/storage_wasmfs_emscripten.cpp)
else()
    list(APPEND STXLIB_HOSTED_EMSCRIPTEN_SOURCES src/hosted/emscripten/storage_js_emscripten.cpp)
endif()
set(STXLIB_HOSTED_WINDOWS_SOURCES
    src/hosted/windows/atomic_wait_windows.cpp
    src/hosted/windows/children_windows.cpp
    src/hosted/windows/clocks_windows.cpp
    src/hosted/windows/console_windows.cpp
    src/hosted/windows/desktop_windows.cpp
    src/hosted/windows/entropy_windows.cpp
    src/hosted/windows/environment_windows.cpp
    src/hosted/windows/events_windows.cpp
    src/hosted/windows/file_windows.cpp
    src/hosted/windows/images_windows.cpp
    src/hosted/windows/known_folders_windows.cpp
    src/hosted/windows/local_time_windows.cpp
    src/hosted/windows/managed_thread_windows.cpp
    src/hosted/windows/pages_windows.cpp
    src/hosted/windows/pipes_windows.cpp
    src/hosted/windows/process_windows.cpp
    src/hosted/windows/terminal_windows.cpp
    src/hosted/windows/threads_windows.cpp
    src/hosted/windows/trace_windows.cpp
    src/hosted/windows/utf16.cpp
    src/hosted/windows/wake_windows.cpp
    src/hosted/cache_default.cpp)
if(STXLIB_HOST_FAMILY STREQUAL "windows")
    list(APPEND STXLIB_BOUNDARY_SOURCES ${STXLIB_HOSTED_WINDOWS_SOURCES})
elseif(STXLIB_HOST_FAMILY STREQUAL "macos")
    list(APPEND STXLIB_BOUNDARY_SOURCES ${STXLIB_HOSTED_POSIX_SOURCES} ${STXLIB_HOSTED_MACOS_SOURCES})
elseif(STXLIB_HOST_FAMILY STREQUAL "freebsd")
    list(APPEND STXLIB_BOUNDARY_SOURCES ${STXLIB_HOSTED_POSIX_SOURCES} ${STXLIB_HOSTED_FREEBSD_SOURCES})
elseif(STXLIB_HOST_FAMILY STREQUAL "haiku")
    list(APPEND STXLIB_BOUNDARY_SOURCES ${STXLIB_HOSTED_POSIX_SOURCES} ${STXLIB_HOSTED_HAIKU_SOURCES})
elseif(STXLIB_HOST_FAMILY STREQUAL "emscripten")
    list(APPEND STXLIB_BOUNDARY_SOURCES ${STXLIB_HOSTED_EMSCRIPTEN_POSIX_SOURCES} ${STXLIB_HOSTED_EMSCRIPTEN_SOURCES})
else()
    list(APPEND STXLIB_BOUNDARY_SOURCES ${STXLIB_HOSTED_POSIX_SOURCES} ${STXLIB_HOSTED_LINUX_SOURCES})
endif()
# The I/O layer's backend (io.hpp; docs/dev/io_layer.md, section 4): IOCP
# on Windows, none yet on Emscripten (Loop::create answers unsupported), and
# on the POSIX hosts the shared handle calls (posix/io_posix.cpp) with one
# poller: epoll on Linux, kqueue on macOS and FreeBSD, poll on Haiku
# (whose libbsd kqueue is partial), or poll with STXLIB_IO_POLL, which CI builds on Linux and macOS so the fallback stays
# tested. The blocking edge's thread calls (io_blocking_*.cpp, section 15)
# sit beside each host's handle calls.
option(STXLIB_IO_POLL "Build the I/O layer's poll fallback instead of epoll or kqueue (POSIX hosts)" OFF)
if(STXLIB_HOST_FAMILY STREQUAL "windows")
    list(APPEND STXLIB_BOUNDARY_SOURCES src/hosted/windows/io_windows.cpp src/hosted/windows/io_blocking_windows.cpp)
elseif(STXLIB_HOST_FAMILY STREQUAL "emscripten")
    list(APPEND STXLIB_BOUNDARY_SOURCES src/hosted/emscripten/io_emscripten.cpp)
else()
    list(APPEND STXLIB_BOUNDARY_SOURCES src/hosted/posix/io_posix.cpp src/hosted/posix/io_blocking_posix.cpp)
    if(STXLIB_IO_POLL OR STXLIB_HOST_FAMILY STREQUAL "haiku")
        list(APPEND STXLIB_BOUNDARY_SOURCES src/hosted/posix/io_poll.cpp)
    elseif(STXLIB_HOST_FAMILY STREQUAL "macos" OR STXLIB_HOST_FAMILY STREQUAL "freebsd")
        list(APPEND STXLIB_BOUNDARY_SOURCES src/hosted/kqueue/io_kqueue.cpp)
    else()
        list(APPEND STXLIB_BOUNDARY_SOURCES src/hosted/linux/io_epoll.cpp)
    endif()
endif()
# The display surface (surface.hpp): the framebuffer, the virtual terminal
# and evdev on FreeBSD and Linux (one shared file, one thin file per
# system); every other family reports it unsupported. On Linux the kernel's
# <linux/fb.h>, <linux/input.h>, <linux/kd.h> and <linux/vt.h> are needed,
# which a toolchain need not carry (the musl container's has no kernel
# headers, as for ALSA's <sound/asound.h> below): where one is missing the
# surface is not built, and STXLIB_SURFACE_UNSUPPORTED tells
# src/core/capabilities.cpp, so display_surface answers false there.
set(stxlib_surface_framebuffer OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
    set(stxlib_surface_framebuffer ON)
    list(APPEND STXLIB_BOUNDARY_SOURCES src/hosted/posix/surface_framebuffer.cpp
         src/hosted/freebsd/surface_framebuffer_freebsd.cpp)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT EMSCRIPTEN)
    include(CheckIncludeFileCXX)
    check_include_file_cxx("linux/fb.h" STXLIB_HAVE_LINUX_FB_H)
    check_include_file_cxx("linux/input.h" STXLIB_HAVE_LINUX_INPUT_H)
    check_include_file_cxx("linux/kd.h" STXLIB_HAVE_LINUX_KD_H)
    check_include_file_cxx("linux/vt.h" STXLIB_HAVE_LINUX_VT_H)
    if(STXLIB_HAVE_LINUX_FB_H AND STXLIB_HAVE_LINUX_INPUT_H AND STXLIB_HAVE_LINUX_KD_H AND STXLIB_HAVE_LINUX_VT_H)
        set(stxlib_surface_framebuffer ON)
        list(APPEND STXLIB_BOUNDARY_SOURCES src/hosted/posix/surface_framebuffer.cpp
             src/hosted/linux/surface_framebuffer_linux.cpp)
    else()
        message(STATUS "stxlib: no Linux framebuffer, input or terminal headers; the display surface is not built")
        list(APPEND STXLIB_BOUNDARY_SOURCES src/hosted/surface_unsupported.cpp)
    endif()
else()
    list(APPEND STXLIB_BOUNDARY_SOURCES src/hosted/surface_unsupported.cpp)
endif()

if(stxlib_function_trace)
    list(APPEND STXLIB_BOUNDARY_SOURCES
        src/hosted/trace/entries_${stxlib_trace_arch}.S
        src/hosted/trace/module.cpp)
endif()
# The ManagedThread range's build defaults (include/stxlib/managed_thread.hpp,
# default_managed_thread_configuration): slots, and each slot's MiB of
# address space. A program may instantiate another shape at its start.
# Native targets (all 64-bit): 64 slots of 256 MiB reserve 16 GiB + 1 MiB of
# address space, never charged (Windows MEM_RESERVE; POSIX PROT_NONE with
# MAP_NORESERVE). What is committed at instantiation is the registry (1 MiB)
# and each slot's control pages (256 KiB, 16 MiB in all, of which each Slot's
# own size is written); a run commits its stack and arena as it uses them.
# A process under an address-space limit (ulimit -v) below that is refused
# the range, and every start reports it. Linear memory on the web has no
# reservation (sbrk grows it by the whole range), so its defaults stay small.
if(STXLIB_HOST_FAMILY STREQUAL "emscripten")
    set(stxlib_managed_slots_default 2)
    set(stxlib_managed_slot_mib_default 32)
else()
    set(stxlib_managed_slots_default 64)
    set(stxlib_managed_slot_mib_default 256)
endif()
set(STXLIB_MANAGED_THREAD_SLOTS ${stxlib_managed_slots_default} CACHE STRING
    "ManagedThread slots reserved at instantiation (1 to 256)")
set(STXLIB_MANAGED_THREAD_SLOT_MIB ${stxlib_managed_slot_mib_default} CACHE STRING
    "ManagedThread address space per slot, MiB (4 to 65536)")
if(NOT STXLIB_MANAGED_THREAD_SLOTS MATCHES "^[0-9]+$" OR STXLIB_MANAGED_THREAD_SLOTS LESS 1
   OR STXLIB_MANAGED_THREAD_SLOTS GREATER 256)
    message(FATAL_ERROR "STXLIB_MANAGED_THREAD_SLOTS must be 1 to 256")
endif()
if(NOT STXLIB_MANAGED_THREAD_SLOT_MIB MATCHES "^[0-9]+$" OR STXLIB_MANAGED_THREAD_SLOT_MIB LESS 4
   OR STXLIB_MANAGED_THREAD_SLOT_MIB GREATER 65536)
    message(FATAL_ERROR "STXLIB_MANAGED_THREAD_SLOT_MIB must be 4 to 65536")
endif()
# The shape reaches src/core/managed_thread.cpp as constexpr values in a
# generated header, not as macros (STXC text passes).
set(stxlib_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/stxlib_generated")
file(CONFIGURE OUTPUT "${stxlib_generated_dir}/managed_thread_shape.hpp" CONTENT
"#pragma once

// Generated by STXlib's CMakeLists.txt from STXLIB_MANAGED_THREAD_SLOTS and
// STXLIB_MANAGED_THREAD_SLOT_MIB: the ManagedThread range's build defaults.

#include \"stxlib/types.hpp\"

namespace stxlib::managed {

inline constexpr u32 build_slot_count = @STXLIB_MANAGED_THREAD_SLOTS@;
inline constexpr u64 build_slot_mib = @STXLIB_MANAGED_THREAD_SLOT_MIB@;

} // namespace stxlib::managed
" @ONLY)
add_library(stxlib_boundary STATIC ${STXLIB_BOUNDARY_SOURCES})
if(stxlib_outline_atomics)
    target_sources(stxlib_boundary PRIVATE $<TARGET_OBJECTS:stxlib_outline_atomics>)
endif()
add_library(stxlib::boundary ALIAS stxlib_boundary)
# Whether this boundary holds the trace runtime (the entries and the module's
# word, above): ON exactly when STXlib's own functions are traced. A
# consumer traces its functions only when it is ON, and every target it
# compiles with -fstx-trace links stxlib::boundary (GUI.Forms
# cmake/FunctionTrace.cmake). Exported with the target, so an installed
# STXlib (stx cmake/Stxlib.cmake) answers the same.
set_target_properties(stxlib_boundary PROPERTIES STXLIB_FUNCTION_TRACE ${stxlib_function_trace})
set_property(TARGET stxlib_boundary APPEND PROPERTY EXPORT_PROPERTIES STXLIB_FUNCTION_TRACE)
target_include_directories(stxlib_boundary
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${stxlib_generated_dir})
target_compile_features(stxlib_boundary PUBLIC cxx_std_20)
target_compile_definitions(stxlib_boundary PRIVATE
    $<$<AND:$<PLATFORM_ID:Linux>,$<NOT:$<BOOL:${stxlib_surface_framebuffer}>>>:STXLIB_SURFACE_UNSUPPORTED>
    $<$<BOOL:${stxlib_shadow_on}>:STXLIB_SHADOW>
    $<$<BOOL:${stxlib_tags_on}>:STXLIB_ALLOCATION_TAGS>
    $<$<BOOL:${stxlib_lock_checks_on}>:STXLIB_LOCK_CHECKS>)
target_compile_options(stxlib_boundary PRIVATE ${stxlib_warnings} -fno-exceptions ${stxlib_traced})
# Native traces walk the frame-pointer chain (src/hosted/posix/trace_posix.cpp),
# so every STXlib target keeps frame pointers when shadowing is on.
# Consumers that want full traces through their own frames on Linux build
# their development configurations with the same flag; Apple arm64 keeps
# frame records always.
set(stxlib_frame_pointers $<$<BOOL:${stxlib_shadow_on}>:-fno-omit-frame-pointer>)
target_compile_options(stxlib_boundary PRIVATE ${stxlib_frame_pointers})
if(stxlib_own_exceptions)
    target_compile_definitions(stxlib_boundary PRIVATE STXLIB_STATIC_CXX_RUNTIME)
endif()
if(STXLIB_EXCEPTIONS)
    set_source_files_properties(${STXLIB_EXCEPTION_RECORDER} PROPERTIES COMPILE_OPTIONS "-fexceptions")
else()
    target_compile_definitions(stxlib_boundary PUBLIC STXLIB_NO_EXCEPTION_RECORDER)
endif()
if(stxlib_function_trace)
    # What runs while a program fails, before every allocation, or for the
    # trace's own times.
    foreach(source IN ITEMS core/exception_shadow core/fail_fast core/memory core/report core/require
            core/shadow_frames core/stack_trace hosted/c_library/c_library hosted/cxx_runtime/clocks
            hosted/cxx_runtime/current_exception hosted/emscripten/clocks_emscripten
            hosted/emscripten/trace_emscripten hosted/posix/clocks_posix hosted/posix/trace_posix
            hosted/windows/clocks_windows hosted/windows/trace_windows)
        set_property(SOURCE src/${source}.cpp APPEND PROPERTY COMPILE_OPTIONS -fno-stx-trace)
    endforeach()
endif()
# Each module that links the boundary keeps its copy private (hidden
# symbols) and may be a shared library (position-independent code).
set_target_properties(stxlib_boundary PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    POSITION_INDEPENDENT_CODE ON)
target_link_libraries(stxlib_boundary PUBLIC stxlib_state Threads::Threads)
if(APPLE AND stxlib_own_exceptions)
    # Ahead of every library a target names: a Mach-O link takes a symbol from
    # the first library that has it, and __objc_personality_v0
    # (symbols_itanium.cpp) is libobjc's too, which any framework brings.
    target_link_options(stxlib_boundary INTERFACE "$<TARGET_LINKER_FILE:$<TARGET_NAME:stxlib_state>>")
endif()
if(STXLIB_HOST_FAMILY STREQUAL "windows")
    # BCryptGenRandom (entropy_windows.cpp); ShellExecuteW (desktop_windows.cpp);
    # QueryInterruptTimePrecise and QueryUnbiasedInterruptTimePrecise
    # (clocks_windows.cpp), which kernel32's import library does not carry:
    # Microsoft documents them in api-ms-win-core-realtime-l1-1-1.dll
    # (library mincore). mingw-w64 installs that API set only inside
    # libmincore.a (crt Makefile.am: mincore.mri), so mincore is linked, after
    # kernel32 so that kernel32 still provides every function it exports and
    # mincore only these two.
    # SHGetKnownFolderPath (known_folders_windows.cpp) is shell32's;
    # CoTaskMemFree, which frees its result, is ole32's. K32EnumProcessModules,
    # K32GetModuleInformation and K32GetProcessMemoryInfo (images_windows.cpp,
    # process_windows.cpp; PSAPI_VERSION 2) are kernel32's. WaitOnAddress,
    # WakeByAddressSingle and WakeByAddressAll (atomic_wait_windows.cpp) are
    # in the API set api-ms-win-core-synch-l1-2-0, whose import library is
    # synchronization (mingw-w64's libsynchronization.a, the SDK's
    # Synchronization.lib); kernel32's import library does not carry them.
    # recv, WSARecv, WSASend and ioctlsocket (io_windows.cpp, the I/O
    # layer's adopted TCP sockets) are ws2_32's.
    target_link_libraries(stxlib_boundary PUBLIC bcrypt shell32 ole32 kernel32 mincore synchronization ws2_32 advapi32)
elseif(STXLIB_HOST_FAMILY STREQUAL "glibc")
    # dlopen, dlsym, dladdr and dl_iterate_phdr (library_posix.cpp,
    # image_regions_elf.cpp): libc itself from glibc 2.34; CMAKE_DL_LIBS
    # names libdl for older glibc and is empty where none is needed.
    target_link_libraries(stxlib_boundary PUBLIC ${CMAKE_DL_LIBS})
    # One unwinder per process. glibc runs pthread_exit and cancellation on
    # libgcc_s's _Unwind_ForcedUnwind (it dlopens libgcc_s.so.1, nptl/unwind.c).
    # LLVM's release archive (the pinned toolchain, template_harness
    # linux_llvm.py) builds libc++abi.so.1 against LLVM's libunwind.so.1, and
    # the driver links libgcc_s only --as-needed, so libunwind's _Unwind_*
    # come first in the process's symbol scope. libc++abi's personality,
    # called by libgcc's unwinder during the forced unwind, then reads
    # libgcc's context through libunwind's accessors, and the thread crashes
    # before any gate sees the unwind (death case gate_cancelled: SIGSEGV in
    # place of its report, since the archive's runtimes reached the loader,
    # template_harness 97ef284). libgcc_s as a direct dependency, ahead of
    # libc++, puts its _Unwind_* first, so every unwind in the process, the
    # forced one included, runs on libgcc's.
    check_cxx_source_compiles([=[
#include <version>
#if !defined(_LIBCPP_VERSION)
#error not libc++
#endif
int main() { return 0; }
]=] stxlib_libcxx_on_glibc)
    # With STXlib's own exception runtime no exception of ours uses any
    # _Unwind_ function, and its personality reads libgcc_s's contexts with
    # libgcc_s's functions.
    if(stxlib_libcxx_on_glibc AND NOT stxlib_own_exceptions)
        # The shared object by its file name: `-lgcc_s` finds libgcc_s.so, which on
        # Debian and Ubuntu is a linker script naming libgcc.a too, so the static
        # archive came ahead of STXlib's own outline-atomics helpers and both
        # copies of __aarch64_* were linked (linux-arm64, stx_fontpack_tool).
        target_link_options(stxlib_boundary INTERFACE "LINKER:--push-state,--no-as-needed,-l:libgcc_s.so.1,--pop-state")
    endif()
elseif(STXLIB_HOST_FAMILY STREQUAL "emscripten")
    # Settings at emscripten 6.0.13 (src/settings.js, each setting's comment):
    # - -pthread: threads as Web Workers over a SharedArrayBuffer.
    # - PTHREAD_POOL_SIZE and PTHREAD_POOL_SIZE_STRICT=2: a fixed pool made at
    #   start, and pthread_create failing with EAGAIN when it is used up
    #   rather than waiting for a new worker, which a thread that blocks
    #   without returning to the event loop would wait on forever.
    # - ABORTING_MALLOC=0 and ALLOW_MEMORY_GROWTH=1: malloc returns null when
    #   memory cannot grow (growMemory catches the failure,
    #   src/lib/libcore.js:211-235, and emscripten_resize_heap reports it,
    #   :252-262), so STXlib's allocator reports out_of_memory and never
    #   aborts or unwinds (decisions/2026-11-15-early-exit-integrity.md:
    #   "Allocators must not unwind"). ABORTING_MALLOC defaults on
    #   (settings.js:165) and the default memory does not grow (:230).
    # - FORCE_FILESYSTEM and -lidbfs.js (the js file system) or WASMFS.
    # - EXIT_RUNTIME only when STXLIB_EMSCRIPTEN_EXIT_RUNTIME is on.
    # - STACK_SIZE=4194304: the main thread's stack, the size STXlib gives
    #   every thread it starts (threads.hpp, default_thread_stack_bytes).
    #   Emscripten's default is 64 KiB (settings.js, STACK_SIZE), and its
    #   stack grows down into the static data with no guard: at -O3
    #   stxlib_sequence_tree_tests' main, every check inlined, needs about
    #   97 KiB and overwrote the allocator's region directory, whose next
    #   release then refused a block of its own.
    # - STACK_OVERFLOW_CHECK=2 in test builds: every stack pointer move is
    #   checked against the stack's bounds, so an overflow aborts at the
    #   frame that makes it instead of corrupting static data.
    # A program linking these settings itself must use the same values
    # (the pool's size is reported from STXLIB_EMSCRIPTEN_POOL_SIZE).
    target_compile_definitions(stxlib_boundary PRIVATE
        STXLIB_EMSCRIPTEN_POOL_SIZE=$<IF:$<BOOL:${STXLIB_EMSCRIPTEN_THREADS}>,${STXLIB_EMSCRIPTEN_POOL_SIZE},0>
        $<$<BOOL:${STXLIB_EMSCRIPTEN_EXIT_RUNTIME}>:STXLIB_EMSCRIPTEN_EXIT_RUNTIME>
        $<$<STREQUAL:${STXLIB_EMSCRIPTEN_FILESYSTEM},wasmfs>:STXLIB_EMSCRIPTEN_WASMFS>)
    # STXLIB_EMSCRIPTEN_THREADS OFF: one thread, the page's (a module that
    # needs no SharedArrayBuffer, so no cross-origin isolation). Nothing is
    # compiled or linked with -pthread: the toolchain file adds it to every
    # translation unit and link only with the option on (cmake/
    # emscripten.cmake), and Threads::Threads must carry none (checked
    # below). There is no pool, Thread::start refuses (Emscripten's
    # pthread_create stub answers ENOTSUP), and the memory is the program's
    # own, sized when it is linked: it calls stxlib_web_fixed_memory
    # (cmake/StxlibWebMemory.cmake), as STXlib's tests do below.
    # stxlib_web_threads_off checks every target of such a build.
    if(NOT STXLIB_EMSCRIPTEN_THREADS)
        foreach(property IN ITEMS INTERFACE_COMPILE_OPTIONS INTERFACE_LINK_OPTIONS INTERFACE_LINK_LIBRARIES)
            get_target_property(threads_value Threads::Threads ${property})
            if(threads_value AND threads_value MATCHES "pthread")
                message(FATAL_ERROR "STXLIB_EMSCRIPTEN_THREADS is OFF, but Threads::Threads carries '${threads_value}' (${property}): every target linking it would be a threaded module")
            endif()
        endforeach()
        if(CMAKE_CXX_FLAGS MATCHES "-pthread" OR CMAKE_C_FLAGS MATCHES "-pthread" OR CMAKE_EXE_LINKER_FLAGS MATCHES "-pthread")
            message(FATAL_ERROR "STXLIB_EMSCRIPTEN_THREADS is OFF, but the cached compiler or linker flags hold -pthread: configure a fresh build directory with -DSTXLIB_EMSCRIPTEN_THREADS=OFF given at the first configure")
        endif()
    endif()
    if(STXLIB_EMSCRIPTEN_THREADS)
        target_compile_options(stxlib_boundary PUBLIC -pthread)
        target_link_options(stxlib_boundary INTERFACE
            -pthread
            "SHELL:-s PTHREAD_POOL_SIZE=${STXLIB_EMSCRIPTEN_POOL_SIZE}"
            "SHELL:-s PTHREAD_POOL_SIZE_STRICT=2"
            "SHELL:-s ABORTING_MALLOC=0"
            "SHELL:-s ALLOW_MEMORY_GROWTH=1"
            "SHELL:-s FORCE_FILESYSTEM=1"
            "SHELL:-s STACK_SIZE=4194304")
    else()
        target_link_options(stxlib_boundary INTERFACE "SHELL:-s FORCE_FILESYSTEM=1")
    endif()
    if(STXLIB_TESTS)
        target_link_options(stxlib_boundary INTERFACE "SHELL:-s STACK_OVERFLOW_CHECK=2")
    endif()
    if(STXLIB_EMSCRIPTEN_FILESYSTEM STREQUAL "wasmfs")
        target_link_options(stxlib_boundary INTERFACE "SHELL:-s WASMFS=1")
    else()
        target_link_options(stxlib_boundary INTERFACE -lidbfs.js)
    endif()
    if(STXLIB_EMSCRIPTEN_EXIT_RUNTIME)
        target_link_options(stxlib_boundary INTERFACE "SHELL:-s EXIT_RUNTIME=1")
    endif()
    if(STXLIB_EMSCRIPTEN_THREADS)
        target_compile_options(stxlib_state PUBLIC -pthread)
    endif()
endif()
# The web's one heap (malloc_emscripten.cpp, above): Emscripten's libmalloc
# is left out of every program that links stxlib_state, threads on or off,
# and STXLIB_WEB_OWN_MALLOC tells a consumer that malloc is STXlib's (the
# census in include/stxlib/web_memory.hpp; GUI.Forms' gfMemory).
if(stxlib_web_own_malloc)
    target_link_options(stxlib_state INTERFACE "SHELL:-s MALLOC=none")
    target_compile_definitions(stxlib_state PUBLIC STXLIB_WEB_OWN_MALLOC)
endif()
# musl and FreeBSD carry the dl* functions in libc (FreeBSD: lib/libc/gen/
# dlfcn.c:65-149 at fb9033d2876d, the stubs rtld-elf replaces), and macOS in
# libSystem, so nothing more is linked there. Haiku's libroot has dlopen
# and dladdr; dl_iterate_phdr is libbsd's and the sockets are libnetwork's.
if(STXLIB_HOST_FAMILY STREQUAL "haiku")
    target_link_libraries(stxlib_boundary PUBLIC bsd network)
endif()
if(STXLIB_HOST_FAMILY STREQUAL "windows")
    # Static libc++ in every module (stx_auxlib docs/ALLOCATOR_OWNERSHIP.md,
    # 2.3): a shared libc++ DLL binds its own operator new and delete.
    set(_stxlib_link_flags
        "${CMAKE_CXX_FLAGS} ${CMAKE_EXE_LINKER_FLAGS} ${CMAKE_SHARED_LINKER_FLAGS} ${CMAKE_MODULE_LINKER_FLAGS}")
    if(_stxlib_link_flags MATCHES "-shared-libstdc\\+\\+|-shared-libgcc|libc\\+\\+\\.dll")
        message(FATAL_ERROR "STXlib on Windows requires the static C++ runtime; the flags ask for a shared one")
    endif()
endif()

# ---- stxlib::algorithms -----------------------------------------------------
# Host-free algorithms (decision M1 = 1; A0 migration note 3.1): they use
# stxlib::boundary's vocabulary and services (the environment, entropy,
# stxlib_state) and make no host call of their own. Ported from stx_auxlib
# b6e330a (PROVENANCE.md, batch 3c and later).
# The owned transcendental kernels (include/stxlib/math.hpp), one source and
# table header per family under src/algorithms/math/, from stx_auxlib
# b6e330a. Each kernel source compiles once per variant
# (src/algorithms/math/variant.hpp); dispatch.cpp selects among them
# (namespace stxlib::math::unflushed), and flush.cpp defines the public
# functions over those with STXlib's subnormal rule (batch 3c8).
set(STXLIB_MATH_KERNEL_SOURCES
    src/algorithms/math/atan.cpp
    src/algorithms/math/cbrt.cpp
    src/algorithms/math/completions.cpp
    src/algorithms/math/exp.cpp
    src/algorithms/math/half_turn.cpp
    src/algorithms/math/hyperbolic.cpp
    src/algorithms/math/hypot.cpp
    src/algorithms/math/log.cpp
    src/algorithms/math/pow.cpp
    src/algorithms/math/region.cpp
    src/algorithms/math/sincos.cpp
    src/algorithms/math/tan.cpp
    src/algorithms/math/trig_region.cpp)
# Two paths for some kernels (src/algorithms/math/paths.hpp): today's and the
# region kernels (region.cpp, trig_region.cpp). Every build compiles both;
# these switches choose the one the public functions take, and every target
# here sees them (the tests pick their frozen hashes by them). Defaults: the
# faster path at today's accuracy, from the R2 bench (region only for sincos,
# sin, cos and tan of a double; paths.hpp says why for each); keep them equal
# to paths.hpp's.
option(STXLIB_MATH_REGION_POW_DOUBLE "pow(double) takes the region kernel" OFF)
option(STXLIB_MATH_REGION_POW_FLOAT "pow(float) takes the region round, test, decide path" OFF)
option(STXLIB_MATH_REGION_LOG_FLOAT "log, log2, log10 (float) take the region kernels" OFF)
option(STXLIB_MATH_REGION_HYPOT_FLOAT "hypot(float) takes the region kernel" OFF)
option(STXLIB_MATH_REGION_TRIG_DOUBLE "sincos, sin, cos and tan (double) take the region kernels" ON)
add_compile_definitions(
    STXLIB_MATH_REGION_POW_DOUBLE=$<BOOL:${STXLIB_MATH_REGION_POW_DOUBLE}>
    STXLIB_MATH_REGION_POW_FLOAT=$<BOOL:${STXLIB_MATH_REGION_POW_FLOAT}>
    STXLIB_MATH_REGION_LOG_FLOAT=$<BOOL:${STXLIB_MATH_REGION_LOG_FLOAT}>
    STXLIB_MATH_REGION_HYPOT_FLOAT=$<BOOL:${STXLIB_MATH_REGION_HYPOT_FLOAT}>
    STXLIB_MATH_REGION_TRIG_DOUBLE=$<BOOL:${STXLIB_MATH_REGION_TRIG_DOUBLE}>)
set(STXLIB_MATH_SOURCES
    ${STXLIB_MATH_KERNEL_SOURCES}
    src/algorithms/math/constants.cpp
    src/algorithms/math/dispatch.cpp
    src/algorithms/math/flush.cpp)
# x86-64 builds carry two kernel variants, v128 (SSE2) and avx2_fma, and
# call the one the process's SIMD level selects (include/stxlib/simd.hpp).
# Every other build has one native variant.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|x86_64|amd64)$")
    set(STXLIB_MATH_DISPATCH_DEFAULT ON)
else()
    set(STXLIB_MATH_DISPATCH_DEFAULT OFF)
endif()
option(STXLIB_MATH_DISPATCH "Build the x86-64 v128 and avx2_fma math variants and select at run time"
    ${STXLIB_MATH_DISPATCH_DEFAULT})
# CRC-32C (include/stxlib/crc32c.hpp): on, the hardware path is compiled and
# chosen at run time from what the CPU has; off (GUI.Forms' high-integrity
# build), the path is fixed at build time by the compiler's target.
option(STXLIB_CRC32C_DISPATCH "Detect the CRC-32C instructions at run time" ON)
# The SIMD path a process runs when nothing requests one (include/stxlib/simd.hpp,
# Path): each kernel family's autovectorized portable form, or its hand-written
# intrinsics. stx_skia takes the same cache entry, so the stx root sets both.
set(STX_SIMD_DEFAULT_PATH "autovectorized" CACHE STRING
    "The default SIMD path: autovectorized or intrinsics (STX_SIMD_PATH overrides it at run time)")
set_property(CACHE STX_SIMD_DEFAULT_PATH PROPERTY STRINGS autovectorized intrinsics)
if(NOT STX_SIMD_DEFAULT_PATH MATCHES "^(autovectorized|intrinsics)$")
    message(FATAL_ERROR "STX_SIMD_DEFAULT_PATH must be autovectorized or intrinsics, not "
        "'${STX_SIMD_DEFAULT_PATH}'")
endif()
# The kernels' bit-identical results need floating-point contraction off.
# Every target here has it (stxlib_fp_options above); the math targets name
# it again so that a change to the directory option cannot reach them
# unnoticed.
set(stxlib_math_options ${stxlib_fp_options})

# stxlib::xml (include/stxlib/xml.hpp): the bounded XML reader and writer,
# moved from GUI.Forms in 1.0.7 (J8). These files are its bounded core
# (src/algorithms/xml/core.hpp): they name no allocator call, which the
# ctest stxlib_xml_bounded_surface proves on their objects.
set(STXLIB_XML_BOUNDED_SOURCES
    src/algorithms/xml/characters.cpp
    src/algorithms/xml/document.cpp
    src/algorithms/xml/reader.cpp
    src/algorithms/xml/storage.cpp
    src/algorithms/xml/writer.cpp)
# Hardened builds read and write XML only into fixed storage (the owner,
# 2026-11-29: "the xml implementation would need to have its own memory and
# be pre-allocated and never use more than that"). ON leaves read() and the
# Utf8String writer out of the library and out of xml.hpp, so a call to
# them is a compile error, not a run-time refusal. It follows the
# fixed-region allocator (STXC G1), the build that allocates nothing after
# start-up, and is on by default there; it may be set on its own.
if(NOT STXLIB_MINMALLOCPP_FIXED_REGION STREQUAL "OFF")
    set(stxlib_xml_bounded_only_default ON)
else()
    set(stxlib_xml_bounded_only_default OFF)
endif()
option(STXLIB_XML_BOUNDED_ONLY "stxlib::xml declares only its bounded forms (Storage, the bounded Writer)"
    ${stxlib_xml_bounded_only_default})

set(STXLIB_ALGORITHMS_SOURCES
    ${STXLIB_MATH_SOURCES}
    src/algorithms/calendar.cpp
    src/algorithms/conv/canon.cpp
    src/algorithms/conv/field.cpp
    src/algorithms/conv/kernels.cpp
    src/algorithms/conv/kernels_avx2_fma.cpp
    src/algorithms/conv/kernels_scalar.cpp
    src/algorithms/conv/kernels_v128.cpp
    src/algorithms/conv/line_field.cpp
    src/algorithms/conv/surface.cpp
    src/algorithms/crc32c.cpp
    src/algorithms/conv/transfer.cpp
    # stxlib::drape (include/stxlib/drape.hpp): the obstacle-projected plate
    # relaxation, its two kernels compiled once per SIMD tier
    # (src/algorithms/drape/variant.inc, as conv's).
    src/algorithms/drape/kernels.cpp
    src/algorithms/drape/kernels_avx2_fma.cpp
    src/algorithms/drape/kernels_scalar.cpp
    src/algorithms/drape/kernels_v128.cpp
    src/algorithms/drape/relax.cpp
    src/algorithms/case_folding.cpp
    src/algorithms/textlayout/analysis.cpp
    src/algorithms/textlayout/line_break.cpp
    src/algorithms/hash.cpp
    src/algorithms/markdown/blocks.cpp
    src/algorithms/markdown/characters.cpp
    src/algorithms/markdown/entities.cpp
    src/algorithms/markdown/inlines.cpp
    src/algorithms/markdown/lines.cpp
    src/algorithms/markdown/links.cpp
    src/algorithms/markdown/parse.cpp
    src/algorithms/numeric_text.cpp
    # stxlib::json (include/stxlib/json.hpp, json_tape.hpp): the one JSON
    # reader. tape_reader.cpp and number.cpp are its core, which calls no
    # allocator, host or state (the web interface links them alone);
    # allocating.cpp is the only file that allocates.
    src/algorithms/json/allocating.cpp
    src/algorithms/json/document.cpp
    src/algorithms/json/number.cpp
    src/algorithms/json/tape_reader.cpp
    src/algorithms/json/writer.cpp
    # stxlib::path_data (include/stxlib/path_data.hpp): the one SVG path
    # data reader, shared by stx_svg and GUI.Forms' theme language.
    src/algorithms/path_data.cpp
    src/algorithms/precedence.cpp
    src/algorithms/frozen_map.cpp
    src/algorithms/hash_map.cpp
    src/algorithms/ordered_map.cpp
    # stx_fft (include/stxlib/fft.hpp): the plans, and BFFT's DIF and DIT
    # kernels compiled per SIMD tier (kernels_v128.cpp builds both forms; the
    # vector128 and avx2_fma files are empty where the tier does not exist,
    # and avx2_fma's code is compiled for that target by an attribute, never
    # by a command-line -mavx2).
    src/algorithms/fft/plan.cpp
    src/algorithms/fft/kernels_scalar.cpp
    src/algorithms/fft/kernels_v128.cpp
    src/algorithms/fft/kernels_avx2_fma.cpp
    # The PSFT (src/algorithms/fft/walk.inc; the plain mode's from N = 16, the
    # shifted mode's at every size) per walk tier: the
    # exact build on plain lanes everywhere, on 128-bit vectors, and the fused
    # build on 128-bit vectors (NEON; SSE with FMA3 through an attribute).
    src/algorithms/fft/walk_plan.cpp
    src/algorithms/fft/walk_portable.cpp
    src/algorithms/fft/walk_exact128.cpp
    src/algorithms/fft/walk_fused128.cpp
    src/algorithms/glyphs/font_cff.cpp
    src/algorithms/glyphs/font_file.cpp
    src/algorithms/glyphs/font_names.cpp
    src/algorithms/glyphs/font_truetype.cpp
    src/algorithms/glyphs/glyph_face.cpp
    src/algorithms/glyphs/glyph_store.cpp
    src/algorithms/glyphs/turn_lattice.cpp
    src/algorithms/glyphs/hinter.cpp
    src/algorithms/glyphs/layout_tables.cpp
    src/algorithms/glyphs/shape_buffer.cpp
    src/algorithms/glyphs/shape_unicode.cpp
    src/algorithms/glyphs/unicode_properties.cpp
    src/algorithms/glyphs/shape_plan.cpp
    src/algorithms/glyphs/shape_apply.cpp
    src/algorithms/glyphs/shape_text.cpp
    src/algorithms/glyphs/glyph_shape.cpp
    src/algorithms/glyphs/hinter_accents.cpp
    src/algorithms/glyphs/hinter_align.cpp
    src/algorithms/glyphs/hinter_edges.cpp
    src/algorithms/glyphs/hinter_fit.cpp
    src/algorithms/glyphs/hinter_metrics.cpp
    src/algorithms/glyphs/hinter_outline.cpp
    src/algorithms/glyphs/hinter_segments.cpp
    src/algorithms/glyphs/mask.cpp
    src/algorithms/random.cpp
    src/algorithms/row_height_index.cpp
    # stxlib::settings (include/stxlib/settings.hpp): the settings store. It
    # writes its values through numeric text and checks each file with
    # BLAKE2s, both algorithms; its files and web storage are the boundary's.
    src/algorithms/settings.cpp
    src/algorithms/simd.cpp
    src/algorithms/stx_btree/sequence_revision.cpp
    src/algorithms/syntax/css.cpp
    src/algorithms/syntax/document.cpp
    src/algorithms/syntax/engine.cpp
    src/algorithms/syntax/languages.cpp
    src/algorithms/syntax/markup.cpp
    src/algorithms/voting.cpp
    ${STXLIB_XML_BOUNDED_SOURCES})
# stxlib::xml's allocating forms (read(), the Utf8String writer), left out
# of a bounded-only build (below).
if(NOT STXLIB_XML_BOUNDED_ONLY)
    list(APPEND STXLIB_ALGORITHMS_SOURCES src/algorithms/xml/allocating.cpp)
endif()
add_library(stxlib_algorithms STATIC ${STXLIB_ALGORITHMS_SOURCES})
if(STXLIB_XML_BOUNDED_ONLY)
    # Public: every consumer sees the bounded-only header (xml.hpp), so a
    # call to read() or the Utf8String writer does not compile anywhere.
    target_compile_definitions(stxlib_algorithms PUBLIC STXLIB_XML_BOUNDED_ONLY=1)
endif()
if(stxlib_outline_atomics)
    target_sources(stxlib_algorithms PRIVATE $<TARGET_OBJECTS:stxlib_outline_atomics>)
endif()
add_library(stxlib::algorithms ALIAS stxlib_algorithms)
# The checked-lane configuration (STXC C2, src/algorithms/fft/checked_lanes.hpp):
# every FFT lane load and store checks its bytes against the extents the
# plan set up, and the library and the run are built with address sanitizer
# so the scalar subscripts are checked over the same exhaustive domain. A test
# configuration only: never install or link such a build into a program.
option(STXLIB_FFT_CHECKED_LANES "Build the FFT with checked lane helpers and run tests/fft_checked_lanes_tests.cpp" OFF)
if(STXLIB_FFT_CHECKED_LANES)
    target_compile_definitions(stxlib_algorithms PUBLIC STXLIB_FFT_CHECKED_LANES=1)
    target_compile_options(stxlib_algorithms PUBLIC -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(stxlib_algorithms PUBLIC -fsanitize=address)
endif()
target_include_directories(stxlib_algorithms
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(stxlib_algorithms PUBLIC cxx_std_20)
target_compile_options(stxlib_algorithms PRIVATE ${stxlib_warnings} -fno-exceptions ${stxlib_traced} ${stxlib_frame_pointers})
set_target_properties(stxlib_algorithms PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    POSITION_INDEPENDENT_CODE ON)
target_link_libraries(stxlib_algorithms PUBLIC stxlib_boundary)
# simd.cpp reaches stxlib_state, whose layout key carries the build type
# (state.hpp, layout 9), so this target has STXLIB_SHADOW as the boundary does.
target_compile_definitions(stxlib_algorithms PRIVATE $<$<BOOL:${stxlib_shadow_on}>:STXLIB_SHADOW>)
target_compile_options(stxlib_algorithms PRIVATE ${stxlib_math_options})
if(STXLIB_CRC32C_DISPATCH)
    set_property(SOURCE src/algorithms/crc32c.cpp APPEND PROPERTY COMPILE_DEFINITIONS STXLIB_CRC32C_DISPATCH=1)
endif()
if(STX_SIMD_DEFAULT_PATH STREQUAL "intrinsics")
    set_property(SOURCE src/algorithms/simd.cpp APPEND PROPERTY COMPILE_DEFINITIONS STXLIB_SIMD_DEFAULT_INTRINSICS=1)
endif()
if(STXLIB_MATH_DISPATCH)
    target_compile_definitions(stxlib_algorithms PRIVATE STXLIB_MATH_VARIANT=v128 STXLIB_MATH_DISPATCH_X86=1)
    # The avx2_fma variant: the same kernel sources and private options, its
    # own namespace; variant.hpp applies the avx2,fma target to its
    # definitions only, so no command-line -mavx2 reaches shared inline code.
    add_library(stxlib_math_avx2_fma OBJECT ${STXLIB_MATH_KERNEL_SOURCES})
    set_target_properties(stxlib_math_avx2_fma PROPERTIES
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        POSITION_INDEPENDENT_CODE ON)
    target_compile_features(stxlib_math_avx2_fma PRIVATE cxx_std_20)
    target_include_directories(stxlib_math_avx2_fma PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(stxlib_math_avx2_fma PRIVATE STXLIB_MATH_VARIANT=avx2_fma STXLIB_MATH_AVX2_FMA=1)
    target_compile_options(stxlib_math_avx2_fma PRIVATE
        ${stxlib_warnings} -fno-exceptions ${stxlib_frame_pointers} ${stxlib_math_options})
    target_sources(stxlib_algorithms PRIVATE $<TARGET_OBJECTS:stxlib_math_avx2_fma>)
else()
    target_compile_definitions(stxlib_algorithms PRIVATE STXLIB_MATH_VARIANT=native)
endif()

# stx_mcp: a Model Context Protocol server over anonymous pipes
# (include/stxlib/mcp.hpp; channels and pipes are the boundary's). Its own
# target, so a program that serves no model links none of it. It reads and
# writes JSON through stxlib::json (stxlib_algorithms).
set(STXLIB_MCP_SOURCES
    src/mcp/protocol.cpp
    src/mcp/schema.cpp
    src/mcp/server.cpp
    src/mcp/skills.cpp)
add_library(stxlib_mcp STATIC ${STXLIB_MCP_SOURCES})
add_library(stxlib::mcp ALIAS stxlib_mcp)
target_include_directories(stxlib_mcp
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(stxlib_mcp PUBLIC cxx_std_20)
target_compile_options(stxlib_mcp PRIVATE ${stxlib_warnings} -fno-exceptions ${stxlib_traced} ${stxlib_frame_pointers})
set_target_properties(stxlib_mcp PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    POSITION_INDEPENDENT_CODE ON)
target_link_libraries(stxlib_mcp PUBLIC stxlib_algorithms stxlib_boundary)
# Its headers reach thread state through threads.hpp, as the algorithms do.
target_compile_definitions(stxlib_mcp PRIVATE $<$<BOOL:${stxlib_shadow_on}>:STXLIB_SHADOW>)

# stx_dbus (include/stxlib/dbus.hpp, dbus_connection.hpp): a D-Bus client
# of its own, the wire, SASL EXTERNAL and the bus conversation, over an
# io::Loop stream (the boundary's). No libdbus, GLib or GObject. Its own
# target, so a program that talks to no bus links none of it.
set(STXLIB_DBUS_SOURCES
    src/dbus/wire.cpp
    src/dbus/connection.cpp
    src/dbus/bus.cpp)
add_library(stxlib_dbus STATIC ${STXLIB_DBUS_SOURCES})
add_library(stxlib::dbus ALIAS stxlib_dbus)
target_include_directories(stxlib_dbus
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(stxlib_dbus PUBLIC cxx_std_20)
target_compile_options(stxlib_dbus PRIVATE ${stxlib_warnings} -fno-exceptions ${stxlib_traced} ${stxlib_frame_pointers})
set_target_properties(stxlib_dbus PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    POSITION_INDEPENDENT_CODE ON)
target_link_libraries(stxlib_dbus PUBLIC stxlib_algorithms stxlib_boundary)
target_compile_definitions(stxlib_dbus PRIVATE $<$<BOOL:${stxlib_shadow_on}>:STXLIB_SHADOW>)

# stxlib::audio (include/stxlib/audio.hpp): device streams over each host's
# audio system, the accepted resampler, the stream engine and its state
# machine. Its own target, so a program that plays nothing links none of it
# (and on macOS no audio framework). The engine and the protocol code are
# portable (src/audio/); each host's backend is a hosted module under
# src/hosted/<family>/. No system audio library is loaded on Linux: the
# Pulse backend speaks the native protocol over the I/O layer's local
# sockets, the ALSA backend the kernel's PCM ioctls (<sound/asound.h>, a
# kernel header, where the toolchain has it). On Haiku the BSoundPlayer
# backend (src/hosted/haiku/audio_haiku.cpp, playback only) over the Media
# Kit's libmedia: src/audio/stream.cpp names it there, and it carries the
# audio thread's priority hook as audio_priority_posix.cpp does elsewhere.
# The resampler's kernels are compiled once per SIMD tier
# (src/audio/resampler_kernels.inc; the vector128 and avx2 files are empty
# where the tier does not exist, and the avx2 tier's code is compiled for
# that target by an attribute, never by a command-line -mavx2), as stx_fft's.
set(STXLIB_AUDIO_KERNEL_SOURCES
    src/audio/resampler_kernels_scalar.cpp
    src/audio/resampler_kernels_v128.cpp
    src/audio/resampler_kernels_avx2.cpp)
set(STXLIB_AUDIO_SOURCES
    src/audio/convert.cpp
    src/audio/engine.cpp
    src/audio/inventory.cpp
    src/audio/machine.cpp
    src/audio/null_backend.cpp
    src/audio/pulse_session.cpp
    src/audio/pulse_wire.cpp
    src/audio/resampler.cpp
    ${STXLIB_AUDIO_KERNEL_SOURCES}
    src/audio/resampler_public.cpp
    src/audio/samples.cpp
    src/audio/stream.cpp)
# The ALSA backend needs the kernel's <sound/asound.h>, which a Linux toolchain
# need not carry (the musl container's has no kernel headers): where it is
# missing, ALSA is not built (backend_built(Backend::alsa) is false) and Pulse
# and null remain. STXLIB_AUDIO_ALSA tells src/audio/stream.cpp.
set(stxlib_audio_alsa OFF)
if(STXLIB_HOST_FAMILY MATCHES "^(glibc|musl)$")
    include(CheckIncludeFileCXX)
    check_include_file_cxx("sound/asound.h" STXLIB_HAVE_SOUND_ASOUND_H)
    list(APPEND STXLIB_AUDIO_SOURCES
        src/audio/pulse_backend.cpp
        src/hosted/posix/audio_priority_posix.cpp)
    if(STXLIB_HAVE_SOUND_ASOUND_H)
        list(APPEND STXLIB_AUDIO_SOURCES src/hosted/linux/audio_alsa_linux.cpp)
        set(stxlib_audio_alsa ON)
    else()
        message(STATUS "stxlib::audio: no <sound/asound.h>; the ALSA backend is not built")
    endif()
elseif(STXLIB_HOST_FAMILY STREQUAL "macos")
    list(APPEND STXLIB_AUDIO_SOURCES
        src/hosted/macos/audio_coreaudio_macos.cpp
        src/hosted/posix/audio_priority_posix.cpp)
elseif(STXLIB_HOST_FAMILY STREQUAL "freebsd")
    list(APPEND STXLIB_AUDIO_SOURCES
        src/hosted/freebsd/audio_oss_freebsd.cpp
        src/hosted/posix/audio_priority_posix.cpp)
elseif(STXLIB_HOST_FAMILY STREQUAL "windows")
    list(APPEND STXLIB_AUDIO_SOURCES src/hosted/windows/audio_wasapi_windows.cpp)
elseif(STXLIB_HOST_FAMILY STREQUAL "emscripten")
    list(APPEND STXLIB_AUDIO_SOURCES src/hosted/emscripten/audio_web_emscripten.cpp)
elseif(STXLIB_HOST_FAMILY STREQUAL "haiku")
    list(APPEND STXLIB_AUDIO_SOURCES src/hosted/haiku/audio_haiku.cpp)
endif()
add_library(stxlib_audio STATIC ${STXLIB_AUDIO_SOURCES})
add_library(stxlib::audio ALIAS stxlib_audio)
target_include_directories(stxlib_audio
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(stxlib_audio PUBLIC cxx_std_20)
target_compile_options(stxlib_audio PRIVATE ${stxlib_warnings} -fno-exceptions ${stxlib_traced} ${stxlib_frame_pointers})
set_target_properties(stxlib_audio PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    POSITION_INDEPENDENT_CODE ON)
# The resampler's design reads stxlib::math (stxlib_algorithms).
target_link_libraries(stxlib_audio PUBLIC stxlib_algorithms stxlib_boundary)
target_compile_definitions(stxlib_audio PRIVATE $<$<BOOL:${stxlib_shadow_on}>:STXLIB_SHADOW>
    $<$<BOOL:${stxlib_audio_alsa}>:STXLIB_AUDIO_ALSA>)
if(STXLIB_HOST_FAMILY STREQUAL "macos")
    # AUHAL and the HAL's property calls; CFString for device names.
    target_link_libraries(stxlib_audio PUBLIC "-framework AudioToolbox" "-framework CoreAudio"
        "-framework CoreFoundation")
elseif(STXLIB_HOST_FAMILY STREQUAL "windows")
    # CoCreateInstance and CoTaskMemFree (ole32); MMCSS (avrt).
    target_link_libraries(stxlib_audio PUBLIC ole32 avrt)
elseif(STXLIB_HOST_FAMILY STREQUAL "haiku")
    # BSoundPlayer is the Media Kit's (libmedia), over the application kit's libbe.
    target_link_libraries(stxlib_audio PUBLIC media be)
endif()

option(STXLIB_BUILD_TOOLS "Build STXlib's table generators" OFF)
if(STXLIB_BUILD_TOOLS)
    # Each regenerates its family's table header in src/algorithms/math/ byte
    # for byte, at the path given as its one argument (from stx_auxlib
    # b6e330a).
    foreach(table IN ITEMS atan exp log sincos)
        add_executable(stxlib_gen_${table}_table tools/math/gen_${table}_table.cpp)
        target_compile_features(stxlib_gen_${table}_table PRIVATE cxx_std_20)
        target_compile_options(stxlib_gen_${table}_table PRIVATE -ffp-contract=off -fno-fast-math)
    endforeach()
    # The minimum-remainder search of tools/math/sincos_certificate.py (an
    # ordered index from src/algorithms/stx_btree; unsigned __int128, as
    # every Clang target has).
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        add_executable(stxlib_sincos_minimum_remainder tools/math/sincos_minimum_remainder.cpp)
        target_compile_features(stxlib_sincos_minimum_remainder PRIVATE cxx_std_20)
        target_include_directories(stxlib_sincos_minimum_remainder PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(stxlib_sincos_minimum_remainder PRIVATE stxlib::algorithms)
    endif()
endif()

# ---- tests ------------------------------------------------------------------
if(STXLIB_TESTS)
    enable_testing()
    # The tests drive the lock primitives outside the analysis' rules on
    # purpose (death tests, the IC engine's blocks), so they compile without
    # it; the gate is the library's (STXC F1).
    set(stxlib_test_warnings ${stxlib_warnings} ${stxlib_frame_pointers})
    if(STXLIB_THREAD_SAFETY)
        list(APPEND stxlib_test_warnings -Wno-thread-safety)
    endif()

    # Emscripten: every test runs under Node (CMAKE_CROSSCOMPILING_EMULATOR,
    # cmake/emscripten.cmake) and is linked with EXIT_RUNTIME, so main's
    # status is the process's (the reference conformance test below links
    # no STXlib target, so the option is set for the directory). Tests of
    # services a page lacks (child processes, loaded images, sealed pages,
    # the process's own arguments, a second module) are not built there;
    # tests/emscripten_tests.cpp checks that each of those answers
    # unsupported. A death case runs under the same emulator
    # (tests/death_check.cmake, EMULATOR, '|'-separated).
    set(stxlib_web_tests OFF)
    set(stxlib_emulator_text "")
    if(STXLIB_HOST_FAMILY STREQUAL "emscripten")
        set(stxlib_web_tests ON)
        add_link_options("SHELL:-s EXIT_RUNTIME=1")
        # One thread: every test is linked as a one-thread program is, with
        # its memory fixed at link time (cmake/StxlibWebMemory.cmake), and
        # an allocation past it refused, as with threads on. 512 MiB: no
        # census of the tests' peaks exists yet, and with threads on they
        # grow as they need; this is above the largest one-thread program's
        # 320 MiB (GUI.Forms' page) and well inside wasm32's 4 GiB, and it
        # costs a test nothing it does not touch (linear memory reads as
        # zero until written). A test that needs more aborts in
        # abortOnCannotGrowMemory's place with out_of_memory, by name.
        if(NOT STXLIB_EMSCRIPTEN_THREADS)
            set(STXLIB_WEB_TEST_MEMORY_BYTES 536870912 CACHE STRING
                "Emscripten, threads off: each test's fixed linear memory in bytes (a multiple of 65536)")
            set(stxlib_web_test_region)
            if(STXLIB_MINMALLOCPP_FIXED_REGION STREQUAL "static")
                set(stxlib_web_test_region FIXED_REGION_BYTES ${STXLIB_MINMALLOCPP_FIXED_BYTES})
            endif()
            stxlib_web_fixed_memory_options(stxlib_web_test_memory
                LINEAR_BYTES ${STXLIB_WEB_TEST_MEMORY_BYTES} STACK_BYTES 4194304 EXHAUSTION refuse
                ${stxlib_web_test_region})
            add_link_options(${stxlib_web_test_memory})
        endif()
        string(JOIN "|" stxlib_emulator_text ${CMAKE_CROSSCOMPILING_EMULATOR})
    endif()
    # A test whose parts write tallies into the build tree for its collect
    # step (stxlib_add_sanitizer_shards COLLECT) sees the host's files on
    # the web through NODERAWFS, as the case folding test reads its data
    # (Node's file system in place of the in-memory one). WasmFS does not
    # open the host's files with it (see the case folding test below), so
    # there the parts' tallies are not shared and their collect fails.
    function(stxlib_web_host_files target)
        if(stxlib_web_tests AND NOT STXLIB_EMSCRIPTEN_FILESYSTEM STREQUAL "wasmfs")
            target_link_options(${target} PRIVATE "SHELL:-s NODERAWFS=1")
        endif()
    endfunction()

    set(stxlib_boundary_tests vocabulary memory platform path files threads thread_pool local_time rounding
                               owned_vocabulary owned_text ascii_search heap transcode thread_records channels
                               atomic_word stop_token locks casts trivial_relocation unique_callback math_header
                               batch_queue growable_block)
    # managed_thread_tests jumps out of signal handlers (siglongjmp past the
    # content's frames), which ThreadSanitizer's interceptors do not follow.
    if(NOT stxlib_tsan)
        list(APPEND stxlib_boundary_tests managed_thread)
    endif()
    if(STXLIB_EXCEPTIONS)
        list(APPEND stxlib_boundary_tests gate trampoline shadow)
    endif()
    if(stxlib_web_tests)
        list(APPEND stxlib_boundary_tests emscripten)
    else()
        list(APPEND stxlib_boundary_tests children images pages_wake debugger_anchor pipes io io_machines)
    endif()
    foreach(test_name IN LISTS stxlib_boundary_tests)
        add_executable(stxlib_${test_name}_tests tests/${test_name}_tests.cpp)
        target_link_libraries(stxlib_${test_name}_tests PRIVATE stxlib::boundary)
        target_compile_options(stxlib_${test_name}_tests PRIVATE ${stxlib_test_warnings})
        add_test(NAME stxlib_${test_name}_tests COMMAND stxlib_${test_name}_tests)
    endforeach()
    # managed_thread_tests ends with 77 when the host lost a beat in every
    # heartbeat round (tests/managed_thread_tests.cpp, missed_heartbeat_is_killed):
    # nothing was shown, so it is a skip in the summary, not a pass.
    if(TARGET stxlib_managed_thread_tests)
        set_tests_properties(stxlib_managed_thread_tests PROPERTIES SKIP_RETURN_CODE 77)
    endif()
    # The tests that arm the fault plan (tests/fault_plan.hpp) read the
    # state's layout through state.hpp, whose key carries the build type
    # (STXLIB_SHADOW) as stxlib_state has it.
    foreach(fault_test IN ITEMS managed_thread)
        if(TARGET stxlib_${fault_test}_tests)
            target_include_directories(stxlib_${fault_test}_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
            target_compile_definitions(stxlib_${fault_test}_tests PRIVATE $<$<BOOL:${stxlib_shadow_on}>:STXLIB_SHADOW>)
        endif()
    endforeach()
    # io_tests drives the local endpoints' peer check through the backend's
    # own header (src/hosted/io_backend.hpp, audit R-168).
    if(TARGET stxlib_io_tests)
        target_include_directories(stxlib_io_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    endif()
    # rounding_tests' and heap_tests' sample generators are marked
    # STXLIB_MODULAR (core/checked.hpp).
    target_include_directories(stxlib_rounding_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_include_directories(stxlib_heap_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    # debugger_anchor_tests reads the registry back from stxlib_state's
    # `.stxshdw` section (include/stxlib/debugger_anchor.hpp); it names the
    # state's module through state.hpp and, on ELF and Mach-O, finds it with
    # dladdr.
    if(NOT stxlib_web_tests)
        # io_machines_tests drives the I/O layer's machines
        # (src/core/io/io_machines.hpp), every cell of the spec's tables.
        target_include_directories(stxlib_io_machines_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_include_directories(stxlib_debugger_anchor_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(stxlib_debugger_anchor_tests PRIVATE ${CMAKE_DL_LIBS})
        # state.hpp's layout key carries the build type (STXLIB_SHADOW), as
        # stxlib_state has it.
        target_compile_definitions(stxlib_debugger_anchor_tests PRIVATE $<$<BOOL:${stxlib_shadow_on}>:STXLIB_SHADOW>)
    endif()
    if(stxlib_web_tests AND STXLIB_EMSCRIPTEN_FILESYSTEM STREQUAL "wasmfs")
        target_compile_definitions(stxlib_emscripten_tests PRIVATE STXLIB_TEST_WASMFS)
        target_compile_definitions(stxlib_files_tests PRIVATE STXLIB_TEST_WASMFS)
    endif()
    # emscripten_tests checks the SIMD level (simd.cpp, in stxlib_algorithms).
    if(stxlib_web_tests)
        target_link_libraries(stxlib_emscripten_tests PRIVATE stxlib::algorithms)
    endif()

    # The process's own arguments, compared with argv: the test is started
    # with spaces, quotes, a trailing backslash, an empty argument and one
    # that is not ASCII; the test starts itself again as a child with an
    # argument that is not UTF-8 (POSIX) or holds a lone surrogate (Windows)
    # (tests/process_tests.cpp).
    if(NOT stxlib_web_tests)
        add_executable(stxlib_process_tests tests/process_tests.cpp)
        target_link_libraries(stxlib_process_tests PRIVATE stxlib::boundary)
        target_compile_options(stxlib_process_tests PRIVATE ${stxlib_test_warnings})
        add_test(NAME stxlib_process_tests
            COMMAND stxlib_process_tests "plain" "two words" "" "quote\"inside" "trailing\\" "café")
    endif()

    if(STXLIB_ALLOCATOR STREQUAL "stx_minmallocpp")
        target_compile_definitions(stxlib_memory_tests PRIVATE STXLIB_EXPECT_STX_MINMALLOCPP)
    endif()

    # The Windows host facts the I/O layer's IOCP backend stands on: zero-byte
    # overlapped reads on a pipe and a TCP socket, CancelIoEx on them, and a
    # server pipe instance closed without DisconnectNamedPipe
    # (tests/io_windows_probe.cpp). Host API only, no STXlib; one PASS or FAIL
    # line per probe.
    if(STXLIB_HOST_FAMILY STREQUAL "windows")
        add_executable(stxlib_io_windows_probe tests/io_windows_probe.cpp)
        target_compile_features(stxlib_io_windows_probe PRIVATE cxx_std_20)
        target_compile_options(stxlib_io_windows_probe PRIVATE ${stxlib_test_warnings})
        target_link_libraries(stxlib_io_windows_probe PRIVATE ws2_32 kernel32)
        add_test(NAME stxlib_io_windows_probe COMMAND stxlib_io_windows_probe)
    endif()

    # The host C library's stream lock on stderr held by another thread:
    # _lock_file/_unlock_file on Windows (STXlib's stdio.h and C library),
    # flockfile/funlockfile elsewhere (tests/stream_lock_tests.cpp). Host C
    # library only, no STXlib. A lock never released hangs: the timeout ends
    # it; the case takes about 0.1 s.
    if(NOT stxlib_web_tests)
        add_executable(stxlib_stream_lock_tests tests/stream_lock_tests.cpp)
        target_compile_features(stxlib_stream_lock_tests PRIVATE cxx_std_20)
        target_compile_options(stxlib_stream_lock_tests PRIVATE ${stxlib_test_warnings})
        target_link_libraries(stxlib_stream_lock_tests PRIVATE Threads::Threads)
        add_test(NAME stxlib_stream_lock_tests COMMAND stxlib_stream_lock_tests)
        set_tests_properties(stxlib_stream_lock_tests PROPERTIES TIMEOUT 30)
    endif()

    # A benchmark of stxlib::memory beside the host's malloc
    # (tests/memory_bench.cpp). Not a test: built, never run by ctest.
    add_executable(stxlib_memory_bench tests/memory_bench.cpp)
    target_link_libraries(stxlib_memory_bench PRIVATE stxlib::boundary Threads::Threads)
    target_compile_options(stxlib_memory_bench PRIVATE ${stxlib_test_warnings})

    # A benchmark of trivial relocation and trivial_abi (std:: weak spots
    # audit 2026-12-01, item 2; tests/relocation_bench.cpp): growing a
    # Vector of owners and passing an owner by value, each beside an
    # undeclared owner (the path before the change) and std::unique_ptr.
    # Not a test: built, never run by ctest.
    add_executable(stxlib_relocation_bench tests/relocation_bench.cpp)
    target_link_libraries(stxlib_relocation_bench PRIVATE stxlib::boundary)
    target_compile_options(stxlib_relocation_bench PRIVATE ${stxlib_test_warnings})

    # A benchmark of UniqueCallback beside std::function and CallbackTarget:
    # call and construction cost (tests/unique_callback_bench.cpp). Not a
    # test: built, never run by ctest.
    add_executable(stxlib_unique_callback_bench tests/unique_callback_bench.cpp)
    target_link_libraries(stxlib_unique_callback_bench PRIVATE stxlib::boundary)
    target_compile_options(stxlib_unique_callback_bench PRIVATE ${stxlib_test_warnings})

    # A benchmark of the I/O layer beside today's PipeReader and PipeWriter
    # path: MCP-sized round-trip latency (the headline), bandwidth, system
    # calls, wakeups and context switches per message, CPU per MB, idle
    # wakeups, and the residual (bench/io/io_bench.cpp; docs/dev/io_layer.md,
    # section 14). Not a test: built, never run by ctest.
    if(NOT stxlib_web_tests)
        add_executable(stxlib_io_bench bench/io/io_bench.cpp)
        target_link_libraries(stxlib_io_bench PRIVATE stxlib::boundary Threads::Threads)
        target_compile_options(stxlib_io_bench PRIVATE ${stxlib_test_warnings})
    endif()

    # stx_minmallocpp. Its arithmetic (size classes, the alignment rule, the
    # block index, the free-run lists) is in headers and is checked
    # exhaustively in every configuration. Its behaviour is tested with the
    # allocator's sources linked straight into the test, also in every
    # configuration, whatever backend stxlib_state has.
    add_executable(stxlib_stx_minmallocpp_tests tests/stx_minmallocpp_tests.cpp)
    target_include_directories(stxlib_stx_minmallocpp_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_features(stxlib_stx_minmallocpp_tests PRIVATE cxx_std_20)
    target_compile_options(stxlib_stx_minmallocpp_tests PRIVATE ${stxlib_test_warnings})
    add_test(NAME stxlib_stx_minmallocpp_tests COMMAND stxlib_stx_minmallocpp_tests)
    # The allocator's sources, compiled as stxlib_state compiles them
    # (warnings, no exceptions, hidden visibility) with its entry and exit
    # checks on (page.hpp, STX_MINMALLOCPP_CHECK).
    set(stxlib_stx_minmallocpp_sources
        src/state/stx_minmallocpp/allocator.cpp
        src/state/stx_minmallocpp/heap.cpp
        src/state/stx_minmallocpp/region.cpp)
    if(WIN32)
        list(APPEND stxlib_stx_minmallocpp_sources src/hosted/windows/minmallocpp_os_windows.cpp)
    else()
        list(APPEND stxlib_stx_minmallocpp_sources src/hosted/posix/minmallocpp_os_posix.cpp)
    endif()
    if(STXLIB_HOST_FAMILY STREQUAL "emscripten")
        list(APPEND stxlib_stx_minmallocpp_sources src/hosted/emscripten/minmallocpp_os_emscripten.cpp)
    endif()
    add_library(stxlib_stx_minmallocpp_checked OBJECT ${stxlib_stx_minmallocpp_sources})
    target_include_directories(stxlib_stx_minmallocpp_checked PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_features(stxlib_stx_minmallocpp_checked PRIVATE cxx_std_20)
    target_compile_options(stxlib_stx_minmallocpp_checked PRIVATE ${stxlib_warnings} ${stxlib_frame_pointers} -fno-exceptions)
    target_compile_definitions(stxlib_stx_minmallocpp_checked PRIVATE STXLIB_STX_MINMALLOCPP_CHECKS)
    set_target_properties(stxlib_stx_minmallocpp_checked PROPERTIES
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        POSITION_INDEPENDENT_CODE ON)
    # The same sources without the checks, for the layer-by-layer benchmark
    # (tests/stx_minmallocpp_floor_bench.cpp; built, never run by ctest).
    add_library(stxlib_stx_minmallocpp_plain OBJECT ${stxlib_stx_minmallocpp_sources})
    target_include_directories(stxlib_stx_minmallocpp_plain PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_features(stxlib_stx_minmallocpp_plain PRIVATE cxx_std_20)
    target_compile_options(stxlib_stx_minmallocpp_plain PRIVATE ${stxlib_warnings} ${stxlib_frame_pointers} -fno-exceptions)
    set_target_properties(stxlib_stx_minmallocpp_plain PROPERTIES
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        POSITION_INDEPENDENT_CODE ON)
    # POSIX hosts: it counts page faults with getrusage.
    if(NOT WIN32)
        add_executable(stxlib_stx_minmallocpp_floor_bench tests/stx_minmallocpp_floor_bench.cpp
            $<TARGET_OBJECTS:stxlib_stx_minmallocpp_plain>)
        target_include_directories(stxlib_stx_minmallocpp_floor_bench PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_features(stxlib_stx_minmallocpp_floor_bench PRIVATE cxx_std_20)
        target_compile_options(stxlib_stx_minmallocpp_floor_bench PRIVATE ${stxlib_test_warnings})
        target_link_libraries(stxlib_stx_minmallocpp_floor_bench PRIVATE Threads::Threads $<$<BOOL:${stxlib_outline_atomics}>:stxlib_outline_atomics>)
    endif()

    # The interleaving checker (tests/stx_minmallocpp_interleave.cpp): the
    # same sources with the marks before each shared-memory step turned into
    # hand-overs to the checker, which runs every ordering of the steps with
    # up to two forced switches, each in a child process. POSIX hosts (fork).
    if(NOT WIN32)
        add_library(stxlib_stx_minmallocpp_stepped OBJECT ${stxlib_stx_minmallocpp_sources})
        target_include_directories(stxlib_stx_minmallocpp_stepped PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_features(stxlib_stx_minmallocpp_stepped PRIVATE cxx_std_20)
        target_compile_options(stxlib_stx_minmallocpp_stepped PRIVATE ${stxlib_warnings} ${stxlib_frame_pointers} -fno-exceptions)
        target_compile_definitions(stxlib_stx_minmallocpp_stepped PRIVATE
            STXLIB_STX_MINMALLOCPP_CHECKS STXLIB_STX_MINMALLOCPP_INTERLEAVE)
        add_executable(stxlib_stx_minmallocpp_interleave tests/stx_minmallocpp_interleave.cpp
            $<TARGET_OBJECTS:stxlib_stx_minmallocpp_stepped>)
        target_include_directories(stxlib_stx_minmallocpp_interleave PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        target_compile_features(stxlib_stx_minmallocpp_interleave PRIVATE cxx_std_20)
        target_compile_options(stxlib_stx_minmallocpp_interleave PRIVATE ${stxlib_test_warnings})
        target_compile_definitions(stxlib_stx_minmallocpp_interleave PRIVATE
            STXLIB_STX_MINMALLOCPP_CHECKS STXLIB_STX_MINMALLOCPP_INTERLEAVE)
        target_link_libraries(stxlib_stx_minmallocpp_interleave PRIVATE Threads::Threads $<$<BOOL:${stxlib_outline_atomics}>:stxlib_outline_atomics>)
        # In 7 shards by subtree of the search, 10 with a sanitizer
        # (stxlib_stx_minmallocpp_interleave_0 to _6 or _9; the file's
        # header): whole, it took 94 s on stxlib#16's linux-glibc asan leg
        # (STXlib CI budget: no test over a minute), and shard 3 of 7 took
        # 70 s under TSan. _partition checks the sharding on made-up
        # decision trees.
        stxlib_add_sanitizer_shards(stxlib_stx_minmallocpp_interleave 7 10 COMMAND stxlib_stx_minmallocpp_interleave 2)
        add_test(NAME stxlib_stx_minmallocpp_interleave_partition COMMAND stxlib_stx_minmallocpp_interleave --check-shards)
    endif()

    # The fixed-region backend (STXC G1) in every configuration: the
    # allocator's sources with the backend, a 64 MiB budget, and the test
    # that fills it. Natively the block is one host reservation at start-up
    # (placement 2); on Emscripten it is static storage in the image
    # (placement 0, the one the web's pages run on, reserved having no host
    # reservation there), with wasm32's own geometry: the POSIX layer's page
    # size, yield, stop and thread-exit hook, as stxlib_state takes them
    # with the fixed region.
    set(stxlib_stx_minmallocpp_fixed_placement 2)
    if(STXLIB_HOST_FAMILY STREQUAL "emscripten")
        set(stxlib_stx_minmallocpp_fixed_placement 0)
    endif()
    set(stxlib_stx_minmallocpp_fixed_sources
        src/state/stx_minmallocpp/allocator.cpp
        src/state/stx_minmallocpp/heap.cpp
        src/state/stx_minmallocpp/region.cpp
        src/hosted/fixed_region/minmallocpp_os_fixed.cpp)
    if(WIN32)
        list(APPEND stxlib_stx_minmallocpp_fixed_sources src/hosted/windows/minmallocpp_os_windows.cpp)
    else()
        list(APPEND stxlib_stx_minmallocpp_fixed_sources src/hosted/posix/minmallocpp_os_posix.cpp)
    endif()
    add_executable(stxlib_stx_minmallocpp_fixed_region_tests tests/stx_minmallocpp_fixed_region_tests.cpp
        ${stxlib_stx_minmallocpp_fixed_sources})
    target_include_directories(stxlib_stx_minmallocpp_fixed_region_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_compile_features(stxlib_stx_minmallocpp_fixed_region_tests PRIVATE cxx_std_20)
    target_compile_options(stxlib_stx_minmallocpp_fixed_region_tests PRIVATE ${stxlib_test_warnings})
    target_compile_definitions(stxlib_stx_minmallocpp_fixed_region_tests PRIVATE STXLIB_STX_MINMALLOCPP_CHECKS
        STXLIB_MINMALLOCPP_FIXED_REGION=1 STXLIB_MINMALLOCPP_FIXED_PLACEMENT=${stxlib_stx_minmallocpp_fixed_placement}
        STXLIB_MINMALLOCPP_FIXED_BYTES=67108864ULL STXLIB_MINMALLOCPP_FIXED_GROWABLE_BYTES=16777216ULL)
    target_link_libraries(stxlib_stx_minmallocpp_fixed_region_tests PRIVATE Threads::Threads
        $<$<BOOL:${stxlib_outline_atomics}>:stxlib_outline_atomics>)
    add_test(NAME stxlib_stx_minmallocpp_fixed_region COMMAND stxlib_stx_minmallocpp_fixed_region_tests)
    # The same test with the block placed at the host address that broke
    # it on linux-musl (CI 46323266735): one granule below a region
    # boundary (minmallocpp_os_fixed.cpp, STXLIB_MINMALLOCPP_FIXED_TEST_WORST_ADDRESS),
    # so the run does not depend on where the host's mmap lands.
    add_executable(stxlib_stx_minmallocpp_fixed_worst_tests tests/stx_minmallocpp_fixed_region_tests.cpp
        ${stxlib_stx_minmallocpp_fixed_sources})
    target_include_directories(stxlib_stx_minmallocpp_fixed_worst_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_compile_features(stxlib_stx_minmallocpp_fixed_worst_tests PRIVATE cxx_std_20)
    target_compile_options(stxlib_stx_minmallocpp_fixed_worst_tests PRIVATE ${stxlib_test_warnings})
    target_compile_definitions(stxlib_stx_minmallocpp_fixed_worst_tests PRIVATE STXLIB_STX_MINMALLOCPP_CHECKS
        STXLIB_MINMALLOCPP_FIXED_REGION=1 STXLIB_MINMALLOCPP_FIXED_PLACEMENT=${stxlib_stx_minmallocpp_fixed_placement}
        STXLIB_MINMALLOCPP_FIXED_BYTES=67108864ULL STXLIB_MINMALLOCPP_FIXED_GROWABLE_BYTES=16777216ULL
        STXLIB_MINMALLOCPP_FIXED_TEST_WORST_ADDRESS)
    target_link_libraries(stxlib_stx_minmallocpp_fixed_worst_tests PRIVATE Threads::Threads
        $<$<BOOL:${stxlib_outline_atomics}>:stxlib_outline_atomics>)
    add_test(NAME stxlib_stx_minmallocpp_fixed_worst_address COMMAND stxlib_stx_minmallocpp_fixed_worst_tests)
    # Emscripten, threads on: these programs link no STXlib target, and
    # their block (80 MiB, or 112 MiB with the worst address's two extra
    # regions) lies in the image, past the 16 MiB a threaded module
    # starts with, so each sets its memory, fixed, as one-thread tests
    # take it (above; with threads off they take that one already).
    # FIXED_REGION_BYTES 96 MiB: the size whose span (whole regions plus
    # one) is the larger block's 112 MiB.
    if(stxlib_web_tests AND STXLIB_EMSCRIPTEN_THREADS)
        foreach(fixed_test IN ITEMS stxlib_stx_minmallocpp_fixed_region_tests stxlib_stx_minmallocpp_fixed_worst_tests)
            stxlib_web_fixed_memory(${fixed_test} PRIVATE LINEAR_BYTES 268435456 STACK_BYTES 4194304
                EXHAUSTION refuse FIXED_REGION_BYTES 100663296)
        endforeach()
    endif()
    # Its leaves (tools/object_surface/stx_minmallocpp_fixed.toml), natively:
    # no munmap or VirtualFree, and the one mmap or VirtualAlloc is the
    # block's reservation, so nothing maps memory after start-up.
    if(NOT STXLIB_HOST_FAMILY STREQUAL "emscripten")
        add_library(stxlib_stx_minmallocpp_fixed_checked OBJECT ${stxlib_stx_minmallocpp_fixed_sources})
        target_include_directories(stxlib_stx_minmallocpp_fixed_checked PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_features(stxlib_stx_minmallocpp_fixed_checked PRIVATE cxx_std_20)
        target_compile_options(stxlib_stx_minmallocpp_fixed_checked PRIVATE ${stxlib_warnings} ${stxlib_frame_pointers}
            -fno-exceptions)
        target_compile_definitions(stxlib_stx_minmallocpp_fixed_checked PRIVATE STXLIB_STX_MINMALLOCPP_CHECKS
            STXLIB_MINMALLOCPP_FIXED_REGION=1 STXLIB_MINMALLOCPP_FIXED_PLACEMENT=2
            STXLIB_MINMALLOCPP_FIXED_BYTES=67108864ULL)
        set_target_properties(stxlib_stx_minmallocpp_fixed_checked PROPERTIES
            CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON POSITION_INDEPENDENT_CODE ON)
    endif()

    add_executable(stxlib_stx_minmallocpp_direct_tests tests/stx_minmallocpp_direct_tests.cpp
        $<TARGET_OBJECTS:stxlib_stx_minmallocpp_checked>)
    target_include_directories(stxlib_stx_minmallocpp_direct_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_features(stxlib_stx_minmallocpp_direct_tests PRIVATE cxx_std_20)
    target_compile_options(stxlib_stx_minmallocpp_direct_tests PRIVATE ${stxlib_test_warnings})
    target_link_libraries(stxlib_stx_minmallocpp_direct_tests PRIVATE Threads::Threads $<$<BOOL:${stxlib_outline_atomics}>:stxlib_outline_atomics>)
    add_test(NAME stxlib_stx_minmallocpp_direct_tests COMMAND stxlib_stx_minmallocpp_direct_tests)
    # On Linux and FreeBSD aarch64 these programs link STXlib's
    # outline-atomics helpers (stxlib_outline_atomics, above), so the
    # allocator under test runs the helpers it runs in stxlib_state, not the
    # toolchain's.
    # These programs link no other STXlib target, so on Emscripten they take the
    # memory and thread settings stxlib_boundary gives every program: memory
    # that grows, malloc (and so the allocator's reservations) null rather
    # than an abort when it cannot, and the fixed pool of workers.
    # With threads off they take the one-thread memory every test takes
    # (stxlib_web_fixed_memory, above).
    if(stxlib_web_tests AND STXLIB_EMSCRIPTEN_THREADS)
        set(stxlib_stx_minmallocpp_web_links
            "SHELL:-s ALLOW_MEMORY_GROWTH=1"
            "SHELL:-s ABORTING_MALLOC=0"
            "SHELL:-s PTHREAD_POOL_SIZE=${STXLIB_EMSCRIPTEN_POOL_SIZE}"
            "SHELL:-s PTHREAD_POOL_SIZE_STRICT=2")
        target_link_options(stxlib_stx_minmallocpp_direct_tests PRIVATE ${stxlib_stx_minmallocpp_web_links})
        target_link_options(stxlib_stx_minmallocpp_floor_bench PRIVATE ${stxlib_stx_minmallocpp_web_links})
        target_link_options(stxlib_stx_minmallocpp_interleave PRIVATE ${stxlib_stx_minmallocpp_web_links})
    endif()
    # The web's one heap (src/hosted/emscripten/malloc_emscripten.cpp): every
    # allocation entry lands in stx_minmallocpp (tests/web_own_malloc_tests.cpp),
    # and the program's link map names no member of Emscripten's libmalloc,
    # read beside the map of a probe linked with dlmalloc, its negative
    # control (tests/web_own_malloc_link_tests.py).
    if(stxlib_web_tests AND stxlib_web_own_malloc)
        add_executable(stxlib_web_own_malloc_tests tests/web_own_malloc_tests.cpp)
        target_include_directories(stxlib_web_own_malloc_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_options(stxlib_web_own_malloc_tests PRIVATE ${stxlib_test_warnings})
        target_link_libraries(stxlib_web_own_malloc_tests PRIVATE stxlib::boundary)
        target_link_options(stxlib_web_own_malloc_tests PRIVATE
            "LINKER:--Map=${CMAKE_CURRENT_BINARY_DIR}/stxlib_web_own_malloc_tests.map")
        add_test(NAME stxlib_web_own_malloc_tests COMMAND stxlib_web_own_malloc_tests)
        add_executable(stxlib_web_dlmalloc_probe tests/web_dlmalloc_probe.cpp)
        target_compile_options(stxlib_web_dlmalloc_probe PRIVATE ${stxlib_test_warnings})
        target_link_options(stxlib_web_dlmalloc_probe PRIVATE "SHELL:-s MALLOC=dlmalloc"
            "LINKER:--Map=${CMAKE_CURRENT_BINARY_DIR}/stxlib_web_dlmalloc_probe.map")
        find_package(Python3 COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            stxlib_python_test(NAME stxlib_web_own_malloc_link WEIGHT LIGHT
                COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/web_own_malloc_link_tests.py
                        ${CMAKE_CURRENT_BINARY_DIR}/stxlib_web_own_malloc_tests.map
                        ${CMAKE_CURRENT_BINARY_DIR}/stxlib_web_dlmalloc_probe.map)
        endif()
    endif()
    # The allocator's leaves: every symbol its objects leave undefined is a
    # listed host call or a toolchain helper (tools/check_object_surface.py,
    # template_harness's object surface check, with the component file
    # tools/object_surface/stx_minmallocpp.toml; it needs Python 3.11 for
    # tomllib). The objects are the checked library's, laid out as the Ninja
    # and Makefile generators do.
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND AND CMAKE_NM AND CMAKE_GENERATOR MATCHES "Ninja|Makefiles")
        if(WIN32)
            set(stxlib_stx_minmallocpp_family windows)
        elseif(STXLIB_HOST_FAMILY STREQUAL "emscripten")
            set(stxlib_stx_minmallocpp_family web)
        else()
            set(stxlib_stx_minmallocpp_family posix)
        endif()
        # Sanitizer and integer-check builds allow the instrumentation's
        # runtime entries (the tool's --sanitized); every other build is
        # checked exactly.
        set(stxlib_stx_minmallocpp_sanitized)
        if(stxlib_sanitized)
            set(stxlib_stx_minmallocpp_sanitized --sanitized)
        endif()
        stxlib_python_test(NAME stxlib_stx_minmallocpp_surface WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_object_surface.py
                    --config ${CMAKE_CURRENT_SOURCE_DIR}/tools/object_surface/stx_minmallocpp.toml
                    --nm ${CMAKE_NM} --family ${stxlib_stx_minmallocpp_family}
                    --objects ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/stxlib_stx_minmallocpp_checked.dir
                    ${stxlib_stx_minmallocpp_sanitized})
        if(TARGET stxlib_stx_minmallocpp_fixed_checked)
            stxlib_python_test(NAME stxlib_stx_minmallocpp_fixed_surface WEIGHT LIGHT
                COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_object_surface.py
                        --config ${CMAKE_CURRENT_SOURCE_DIR}/tools/object_surface/stx_minmallocpp_fixed.toml
                        --nm ${CMAKE_NM} --family ${stxlib_stx_minmallocpp_family}
                        --objects ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/stxlib_stx_minmallocpp_fixed_checked.dir
                        ${stxlib_stx_minmallocpp_sanitized})
        endif()
    endif()

    # The thread-safety gate's own check (STXC F1): the uses compile under
    # the gate's flags, the misuses do not.
    if(STXLIB_THREAD_SAFETY AND NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        set(stxlib_thread_safety_compile ${CMAKE_CXX_COMPILER} -std=c++20 -fsyntax-only -Wthread-safety
            -Werror=thread-safety -I${CMAKE_CURRENT_SOURCE_DIR}/include
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/thread_safety_gate_tests.cpp)
        add_test(NAME stxlib_thread_safety_gate COMMAND ${stxlib_thread_safety_compile})
        add_test(NAME stxlib_thread_safety_gate_refuses
            COMMAND ${stxlib_thread_safety_compile} -DSTXLIB_THREAD_SAFETY_MISUSE)
        set_tests_properties(stxlib_thread_safety_gate_refuses PROPERTIES WILL_FAIL TRUE)
    endif()

    # The lifetime gate's own check (roadmap item 12): the sound borrows
    # compile under the gate's flag, each kind of dangling one does not.
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        set(stxlib_lifetime_compile ${CMAKE_CXX_COMPILER} -std=c++20 -fsyntax-only -Werror=dangling
            -I${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/tests/lifetime_gate_tests.cpp)
        add_test(NAME stxlib_lifetime_gate COMMAND ${stxlib_lifetime_compile})
        foreach(stxlib_lifetime_misuse IN ITEMS reference view through)
            string(TOUPPER ${stxlib_lifetime_misuse} stxlib_lifetime_misuse_macro)
            add_test(NAME stxlib_lifetime_gate_refuses_${stxlib_lifetime_misuse}
                COMMAND ${stxlib_lifetime_compile} -DSTXLIB_LIFETIME_MISUSE_${stxlib_lifetime_misuse_macro})
            set_tests_properties(stxlib_lifetime_gate_refuses_${stxlib_lifetime_misuse} PROPERTIES WILL_FAIL TRUE)
        endforeach()
    endif()

    # The display surface's pure parts (core/surface_*.hpp) and its public
    # API where the family has none.
    add_executable(stxlib_surface_tests tests/surface_tests.cpp)
    target_link_libraries(stxlib_surface_tests PRIVATE stxlib::boundary)
    target_include_directories(stxlib_surface_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_surface_tests PRIVATE ${stxlib_test_warnings})
    add_test(NAME stxlib_surface_tests COMMAND stxlib_surface_tests)

    # stxlib::algorithms.
    # xml_tests use read() and the Utf8String writer, which a bounded-only
    # build does not have; xml_bounded_tests run in every build.
    set(stxlib_algorithms_test_names calendar conv conv_surface crc32c drape frozen_map hash hash_map numeric_text ordered_map path_data precedence random simd syntax
        xml_bounded)
    if(NOT STXLIB_XML_BOUNDED_ONLY)
        list(APPEND stxlib_algorithms_test_names xml)
    endif()
    # The settings store on the web family is tested in emscripten_tests.
    if(NOT stxlib_web_tests)
        list(APPEND stxlib_algorithms_test_names settings)
    endif()
    foreach(test_name IN LISTS stxlib_algorithms_test_names)
        add_executable(stxlib_${test_name}_tests tests/${test_name}_tests.cpp)
        target_link_libraries(stxlib_${test_name}_tests PRIVATE stxlib::algorithms)
        # core/checked.hpp (the modular marker) for the tests' own generators.
        target_include_directories(stxlib_${test_name}_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_options(stxlib_${test_name}_tests PRIVATE ${stxlib_test_warnings})
        # drape_tests run solves on several threads at once.
        if(test_name STREQUAL "drape")
            target_link_libraries(stxlib_${test_name}_tests PRIVATE Threads::Threads)
        endif()
        if(test_name STREQUAL "conv")
            stxlib_web_host_files(stxlib_conv_tests)
        endif()
        # conv runs as sections, drape once per SIMD level (below).
        if(NOT test_name MATCHES "^(conv|drape|precedence|settings)$")
            add_test(NAME stxlib_${test_name}_tests COMMAND stxlib_${test_name}_tests)
        endif()
    endforeach()
    # The SIMD path's environment value (simd_tests.cpp): each run sets
    # STX_SIMD_PATH itself before the first selection and checks what is
    # selected; the plain run above makes a request instead.
    if(STX_SIMD_DEFAULT_PATH STREQUAL "intrinsics")
        target_compile_definitions(stxlib_simd_tests PRIVATE STXLIB_SIMD_DEFAULT_INTRINSICS=1)
    endif()
    foreach(path_case IN ITEMS intrinsics autovectorized unknown)
        add_test(NAME stxlib_simd_path_${path_case}_tests COMMAND stxlib_simd_tests --path-environment ${path_case})
    endforeach()
    # precedence in 4 parts (cases dealt, tests/shard.hpp; lifecycle, the
    # longest chain, alone in its part): 61 s on the web tree (NUC,
    # 2026-12-23), 2 s natively.
    target_include_directories(stxlib_precedence_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    stxlib_add_sanitizer_shards(stxlib_precedence_tests 4 4 COMMAND stxlib_precedence_tests)
    # settings in 14 parts, a case each (cases dealt, tests/shard.hpp): in 6
    # parts of two, part 1 (round_trip and two_stores) took 117.8 s in the
    # whole set under load and 43-75 s alone (w10b, 2026-12-28), against
    # ctest's 60 s; every save is durable, two flushes, and a loaded disk
    # spends seconds on each, so two_stores is three cases and no part holds
    # two. A case of a second or more prints its time (shard.hpp), so the
    # next part near its budget names its case.
    if(NOT stxlib_web_tests)
        target_include_directories(stxlib_settings_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests
                                                         ${CMAKE_CURRENT_SOURCE_DIR}/src)
        stxlib_add_sanitizer_shards(stxlib_settings_tests 14 14 COMMAND stxlib_settings_tests)
    endif()
    if(NOT STXLIB_XML_BOUNDED_ONLY)
        set_tests_properties(stxlib_xml_tests PROPERTIES TIMEOUT 300)
    endif()
    # A bounded-only consumer cannot name the allocating forms: the uses
    # compile with the define, the misuses (read(), the Utf8String writer)
    # do not (tests/xml_bounded_refusal_tests.cpp).
    if(NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        set(stxlib_xml_bounded_compile ${CMAKE_CXX_COMPILER} -std=c++20 -fsyntax-only -DSTXLIB_XML_BOUNDED_ONLY=1
            -I${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/tests/xml_bounded_refusal_tests.cpp)
        add_test(NAME stxlib_xml_bounded_only_uses COMMAND ${stxlib_xml_bounded_compile})
        add_test(NAME stxlib_xml_bounded_only_refuses_read
            COMMAND ${stxlib_xml_bounded_compile} -DSTXLIB_XML_REFUSAL_READ)
        add_test(NAME stxlib_xml_bounded_only_refuses_string_writer
            COMMAND ${stxlib_xml_bounded_compile} -DSTXLIB_XML_REFUSAL_STRING_WRITER)
        set_tests_properties(stxlib_xml_bounded_only_refuses_read stxlib_xml_bounded_only_refuses_string_writer
            PROPERTIES WILL_FAIL TRUE)
    endif()
    # STXlib's names first, std's after (include/stxlib/prefer.hpp; owner,
    # 2026-12-13): the cases compile, and each refusal does not
    # (tests/prefer_tests.cpp): std's three-argument remove is never chosen
    # where STXlib has a remove, and the header refuses the wrong scopes.
    if(NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        # With the build's own flags: they name the C++ library's headers where
        # the compiler does not find them itself (the own runtime on Windows).
        separate_arguments(stxlib_prefer_flags NATIVE_COMMAND "${CMAKE_CXX_FLAGS}")
        if(CMAKE_CXX_COMPILER_TARGET)
            list(APPEND stxlib_prefer_flags "--target=${CMAKE_CXX_COMPILER_TARGET}")
        endif()
        set(stxlib_prefer_compile ${CMAKE_CXX_COMPILER} ${stxlib_prefer_flags} -std=c++20 -fsyntax-only
            -I${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/tests/prefer_tests.cpp)
        add_test(NAME stxlib_prefer_cases COMMAND ${stxlib_prefer_compile})
        add_test(NAME stxlib_prefer_refuses_three_arguments
            COMMAND ${stxlib_prefer_compile} -DSTXLIB_PREFER_REFUSAL_THREE_ARGUMENTS)
        add_test(NAME stxlib_prefer_refuses_global_scope
            COMMAND ${stxlib_prefer_compile} -DSTXLIB_PREFER_REFUSAL_GLOBAL_SCOPE)
        add_test(NAME stxlib_prefer_refuses_first_inside
            COMMAND ${stxlib_prefer_compile} -DSTXLIB_PREFER_REFUSAL_FIRST_INSIDE)
        set_tests_properties(stxlib_prefer_refuses_three_arguments stxlib_prefer_refuses_global_scope
            stxlib_prefer_refuses_first_inside PROPERTIES WILL_FAIL TRUE)
    endif()
    # The bounded core's leaves (tools/object_surface/xml_bounded.toml): its
    # objects, built bounded-only, leave undefined nothing but STXlib's
    # requirement report and the compiler's helpers, so no path in them can
    # reach the allocator (Itanium names: the posix family only).
    add_library(stxlib_xml_bounded_checked OBJECT ${STXLIB_XML_BOUNDED_SOURCES})
    target_include_directories(stxlib_xml_bounded_checked PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_features(stxlib_xml_bounded_checked PRIVATE cxx_std_20)
    target_compile_options(stxlib_xml_bounded_checked PRIVATE ${stxlib_warnings} -fno-exceptions
        ${stxlib_frame_pointers})
    target_compile_definitions(stxlib_xml_bounded_checked PRIVATE STXLIB_XML_BOUNDED_ONLY=1)
    set_target_properties(stxlib_xml_bounded_checked PROPERTIES
        CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON POSITION_INDEPENDENT_CODE ON)
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND AND CMAKE_NM AND CMAKE_GENERATOR MATCHES "Ninja|Makefiles" AND NOT WIN32
       AND NOT STXLIB_HOST_FAMILY STREQUAL "emscripten")
        set(stxlib_xml_bounded_sanitized)
        if(stxlib_sanitized)
            set(stxlib_xml_bounded_sanitized --sanitized)
        endif()
        stxlib_python_test(NAME stxlib_xml_bounded_surface WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_object_surface.py
                    --config ${CMAKE_CURRENT_SOURCE_DIR}/tools/object_surface/xml_bounded.toml
                    --nm ${CMAKE_NM} --family posix
                    --objects ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/stxlib_xml_bounded_checked.dir
                    ${stxlib_xml_bounded_sanitized})
    endif()
    # stxlib::xml's round-trip fuzz entry (fuzz/xml_fuzz.cpp, moved from
    # GUI.Forms' tests repository with the reader, J8): in every build as a
    # standalone run over seeded bit flips, and under libFuzzer with
    # STXLIB_XML_FUZZ (Clang only, off by default).
    # It reads with read(), so a bounded-only build has none.
    option(STXLIB_XML_FUZZ "Build stxlib::xml's libFuzzer driver (Clang)" OFF)
    if(NOT STXLIB_XML_BOUNDED_ONLY)
        add_executable(stxlib_xml_fuzz_standalone fuzz/xml_fuzz.cpp)
        target_link_libraries(stxlib_xml_fuzz_standalone PRIVATE stxlib::algorithms)
        target_compile_definitions(stxlib_xml_fuzz_standalone PRIVATE STXLIB_XML_FUZZ_STANDALONE)
        target_compile_options(stxlib_xml_fuzz_standalone PRIVATE ${stxlib_test_warnings})
        add_test(NAME stxlib_xml_fuzz_standalone COMMAND stxlib_xml_fuzz_standalone)
        set_tests_properties(stxlib_xml_fuzz_standalone PROPERTIES TIMEOUT 600)
        if(STXLIB_XML_FUZZ)
            add_executable(stxlib_xml_fuzz fuzz/xml_fuzz.cpp)
            target_link_libraries(stxlib_xml_fuzz PRIVATE stxlib::algorithms)
            target_compile_options(stxlib_xml_fuzz PRIVATE ${stxlib_test_warnings} -fsanitize=fuzzer)
            target_link_options(stxlib_xml_fuzz PRIVATE -fsanitize=fuzzer)
        endif()
    endif()
    # stxlib::mcp: JSON reading and writing, and the server driven by a fake
    # client over pipes (tests/mcp_tests.cpp). Pipes are not a page's, so
    # neither is built for the web.
    if(NOT stxlib_web_tests)
        foreach(test_name IN ITEMS json mcp)
            add_executable(stxlib_${test_name}_tests tests/${test_name}_tests.cpp)
            target_link_libraries(stxlib_${test_name}_tests PRIVATE stxlib::mcp)
            target_compile_options(stxlib_${test_name}_tests PRIVATE ${stxlib_test_warnings})
            add_test(NAME stxlib_${test_name}_tests COMMAND stxlib_${test_name}_tests)
        endforeach()
        # stxlib::json's numbers by class (src/algorithms/json/number.hpp):
        # integer boundaries, correctly rounded hard cases, round trips and,
        # where the library has one, std::from_chars as the oracle.
        add_executable(stxlib_json_number_tests tests/json_number_tests.cpp)
        target_link_libraries(stxlib_json_number_tests PRIVATE stxlib::algorithms)
        target_include_directories(stxlib_json_number_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_options(stxlib_json_number_tests PRIVATE ${stxlib_test_warnings})
        add_test(NAME stxlib_json_number_tests COMMAND stxlib_json_number_tests)
        option(STXLIB_JSON_FUZZ "Build stxlib::json's libFuzzer driver (Clang)" OFF)
        if(STXLIB_JSON_FUZZ)
            add_executable(stxlib_json_fuzz fuzz/json_fuzz.cpp)
            target_link_libraries(stxlib_json_fuzz PRIVATE stxlib::algorithms)
            target_compile_options(stxlib_json_fuzz PRIVATE ${stxlib_test_warnings} -fsanitize=fuzzer)
            target_link_options(stxlib_json_fuzz PRIVATE -fsanitize=fuzzer)
        endif()
        # mcp_tests also checks the schema subset (src/mcp/schema.hpp).
        target_include_directories(stxlib_mcp_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        set_tests_properties(stxlib_mcp_tests PROPERTIES TIMEOUT 120)
    endif()
    # The reader core's fuzz target (fuzz/json_fuzz.cpp): the two kernel
    # sets agree on every input; read, write, read again is stable.
    add_executable(stxlib_json_fuzz_standalone fuzz/json_fuzz.cpp)
    target_link_libraries(stxlib_json_fuzz_standalone PRIVATE stxlib::algorithms)
    target_compile_definitions(stxlib_json_fuzz_standalone PRIVATE STXLIB_JSON_FUZZ_STANDALONE)
    target_compile_options(stxlib_json_fuzz_standalone PRIVATE ${stxlib_test_warnings})
    add_test(NAME stxlib_json_fuzz_standalone COMMAND stxlib_json_fuzz_standalone)
    set_tests_properties(stxlib_json_fuzz_standalone PROPERTIES TIMEOUT 600)
    # Each process fixes its path once. Compare each form against the
    # same scalar document and refusal oracle in its own process.
    foreach(path IN ITEMS autovectorized intrinsics)
        add_test(NAME stxlib_json_fuzz_${path} COMMAND stxlib_json_fuzz_standalone --path ${path})
        set_tests_properties(stxlib_json_fuzz_${path} PROPERTIES TIMEOUT 600)
    endforeach()
    # stxlib::audio by class (tests/audio_*_tests.cpp): the resampler against
    # its accepted error bounds over every rate pair; the Pulse protocol's
    # encoder and decoder against sessions written from the protocol's
    # definition, and the session machine replaying them; the stream state
    # machine against every backend's loss signals, and the null backend's
    # engine through each loss.
    # The layers (a) and (b) on the null backend: samples, channel maps,
    # the SPSC ring, the inventory, fixed blocks, BlockingStream, duplex
    # drift and open's refusals (tests/audio_layers_tests.cpp). The
    # resampler's tests also hold every SIMD tier to the scalar tier's bits.
    foreach(test_name IN ITEMS audio_resampler audio_pulse audio_machine audio_layers)
        add_executable(stxlib_${test_name}_tests tests/${test_name}_tests.cpp)
        target_link_libraries(stxlib_${test_name}_tests PRIVATE stxlib::audio)
        target_include_directories(stxlib_${test_name}_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_options(stxlib_${test_name}_tests PRIVATE ${stxlib_test_warnings})
        if(NOT test_name MATCHES "^audio_(resampler|layers)$")
            add_test(NAME stxlib_${test_name}_tests COMMAND stxlib_${test_name}_tests)
        endif()
    endforeach()
    # audio_layers in 3 parts (cases dealt, tests/shard.hpp; duplex_drift's
    # two skews in two parts): 55 s whole on the web tree (NUC round 12,
    # 2026-12-23).
    stxlib_add_sanitizer_shards(stxlib_audio_layers_tests 3 3 COMMAND stxlib_audio_layers_tests)
    # The resampler's tests in parts (tests/audio_resampler_tests.cpp,
    # --part): the whole program took 170 s under TSan and 61 s under ASan
    # (STXlib CI, 2026-12-20). The parts run every check of the whole.
    # The tiers part in 9 parts (cases dealt, tests/shard.hpp: each rate
    # pair and channel count; 9 deals the 192 kHz inputs apart): 135 s on
    # the web tree (NUC, 2026-12-23), 32 s natively.
    stxlib_add_sanitizer_shards(stxlib_audio_resampler_tests 9 9 COMMAND stxlib_audio_resampler_tests --part tiers)
    foreach(part IN ITEMS tones-1 tones-2 tones-3 tones-4 chunking whole-1 whole-2 whole-3)
        add_test(NAME stxlib_audio_resampler_${part} COMMAND stxlib_audio_resampler_tests --part ${part})
    endforeach()
    # stereo and snr in 3 parts each (cases dealt): 50 and 53 s on the web
    # tree (NUC round 12, 2026-12-23).
    foreach(part IN ITEMS stereo snr)
        stxlib_add_sanitizer_shards(stxlib_audio_resampler_${part} 3 3
            COMMAND stxlib_audio_resampler_tests --part ${part})
    endforeach()
    foreach(shard RANGE 2)
        set_tests_properties(stxlib_audio_layers_tests_${shard} PROPERTIES TIMEOUT 120)
    endforeach()
    # The resampler kernels' loads and stores against the proofs' extents
    # (tests/audio_resampler_extents_tests.cpp): the kernel tiers compiled
    # into the test with STXLIB_AUDIO_LANE_CHECK, not linked from
    # stxlib_audio.
    add_executable(stxlib_audio_resampler_extents_tests tests/audio_resampler_extents_tests.cpp
        ${STXLIB_AUDIO_KERNEL_SOURCES})
    target_link_libraries(stxlib_audio_resampler_extents_tests PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_audio_resampler_extents_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(stxlib_audio_resampler_extents_tests PRIVATE STXLIB_AUDIO_LANE_CHECK)
    target_compile_options(stxlib_audio_resampler_extents_tests PRIVATE ${stxlib_test_warnings})
    add_test(NAME stxlib_audio_resampler_extents_tests COMMAND stxlib_audio_resampler_extents_tests)
    # The resampler under hostile calls and arbitrary designs (fuzz/,
    # ported from the accepted source's fuzz_stream3 and fuzz_create3),
    # standalone under ctest, libFuzzer drivers with STXLIB_AUDIO_FUZZ.
    foreach(fuzz_name IN ITEMS audio_resampler_stream audio_resampler_create)
        add_executable(stxlib_${fuzz_name}_fuzz_standalone fuzz/${fuzz_name}_fuzz.cpp)
        target_link_libraries(stxlib_${fuzz_name}_fuzz_standalone PRIVATE stxlib::audio)
        target_include_directories(stxlib_${fuzz_name}_fuzz_standalone PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
                                   ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        target_compile_definitions(stxlib_${fuzz_name}_fuzz_standalone PRIVATE STXLIB_AUDIO_FUZZ_STANDALONE)
        target_compile_options(stxlib_${fuzz_name}_fuzz_standalone PRIVATE ${stxlib_test_warnings})
    endforeach()
    # In parts by configuration (--shard, tests/shard.hpp), each under the
    # 60 s budget: the create run took 46 to 53 s whole in the plain and
    # Debug trees and over 60 s on Windows and under ASan and TSan; the
    # stream run 10 s in Release and 40 s under TSan before its abort
    # (STXlib CI, 2026-12-20); on the web tree the create run took 386 s
    # and the stream run 232 s in all (NUC, 2026-12-23), so 16 parts each
    # everywhere. The stream run's parts are its 16 prototypes, one a part
    # (fuzz/audio_resampler_stream_fuzz.cpp). The parts run exactly the
    # inputs of the whole.
    stxlib_add_sanitizer_shards(stxlib_audio_resampler_create_fuzz_standalone 16 16
        COMMAND stxlib_audio_resampler_create_fuzz_standalone)
    stxlib_add_sanitizer_shards(stxlib_audio_resampler_stream_fuzz_standalone 16 16
        COMMAND stxlib_audio_resampler_stream_fuzz_standalone)
    option(STXLIB_AUDIO_FUZZ "Build stxlib::audio's resampler libFuzzer drivers (Clang)" OFF)
    if(STXLIB_AUDIO_FUZZ)
        foreach(fuzz_name IN ITEMS audio_resampler_stream audio_resampler_create)
            add_executable(stxlib_${fuzz_name}_fuzz fuzz/${fuzz_name}_fuzz.cpp)
            target_link_libraries(stxlib_${fuzz_name}_fuzz PRIVATE stxlib::audio)
            target_include_directories(stxlib_${fuzz_name}_fuzz PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
            target_compile_options(stxlib_${fuzz_name}_fuzz PRIVATE ${stxlib_test_warnings} -fsanitize=fuzzer)
            target_link_options(stxlib_${fuzz_name}_fuzz PRIVATE -fsanitize=fuzzer)
        endforeach()
    endif()
    # Not tests: built, never run by ctest. The resampler at each tier
    # (bench/audio/resampler_bench.cpp), and the probe people run on a real
    # host (tools/audio_probe/audio_probe.cpp).
    add_executable(stxlib_audio_resampler_bench bench/audio/resampler_bench.cpp)
    target_link_libraries(stxlib_audio_resampler_bench PRIVATE stxlib::audio)
    target_include_directories(stxlib_audio_resampler_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_audio_resampler_bench PRIVATE ${stxlib_test_warnings})
    add_executable(stxlib_audio_probe tools/audio_probe/audio_probe.cpp)
    target_link_libraries(stxlib_audio_probe PRIVATE stxlib::audio)
    target_compile_options(stxlib_audio_probe PRIVATE ${stxlib_test_warnings})
    # stxlib::dbus by class (tests/dbus_tests.cpp): every type's encoding
    # byte for byte against the specification's layout, malformed input of
    # each kind refused, recorded bus conversations replayed at every cut,
    # and a client against a fake bus over a socket pair. Sockets are not a
    # page's, so it is not built for the web.
    if(NOT stxlib_web_tests)
        add_executable(stxlib_dbus_tests tests/dbus_tests.cpp)
        target_link_libraries(stxlib_dbus_tests PRIVATE stxlib::dbus)
        target_compile_options(stxlib_dbus_tests PRIVATE ${stxlib_test_warnings})
        add_test(NAME stxlib_dbus_tests COMMAND stxlib_dbus_tests)
        set_tests_properties(stxlib_dbus_tests PROPERTIES TIMEOUT 60)
    endif()
    # STXlib's outline-atomics helpers (tests/outline_atomics_tests.cpp):
    # every helper against a plain reference on the loop and, where the CPU
    # has LSE, on the LSE path, the register contract, detection, and a
    # concurrent stress run. Elsewhere it checks Features::lse and passes.
    add_executable(stxlib_outline_atomics_tests tests/outline_atomics_tests.cpp)
    target_link_libraries(stxlib_outline_atomics_tests PRIVATE stxlib::algorithms Threads::Threads)
    target_include_directories(stxlib_outline_atomics_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_outline_atomics_tests PRIVATE ${stxlib_test_warnings})
    add_test(NAME stxlib_outline_atomics_tests COMMAND stxlib_outline_atomics_tests)
    # The linked binaries take the helpers from STXlib, not from libgcc or
    # compiler-rt (tools/check_outline_atomics.py): a test program linked
    # through the STXlib targets, one linked from the allocator's objects,
    # a glyph test, and a shared stxlib_state.
    if(stxlib_outline_atomics AND Python3_Interpreter_FOUND AND CMAKE_NM)
        set(stxlib_outline_atomics_binaries
            $<TARGET_FILE:stxlib_outline_atomics_tests>
            $<TARGET_FILE:stxlib_stx_minmallocpp_direct_tests>
            $<TARGET_FILE:stxlib_glyph_shape_tests>)
        if(STXLIB_STATE_SHARED)
            list(APPEND stxlib_outline_atomics_binaries $<TARGET_FILE:stxlib_state>)
        endif()
        stxlib_python_test(NAME stxlib_outline_atomics_link WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_outline_atomics.py
                    --nm ${CMAKE_NM} ${stxlib_outline_atomics_binaries})
    endif()
    # stxlib::syntax's hand tool: a source file as highlighted HTML, and the
    # engine's speed (tests/syntax_show.cpp). Not a ctest.
    add_executable(stxlib_syntax_show tests/syntax_show.cpp)
    target_link_libraries(stxlib_syntax_show PRIVATE stxlib::algorithms)
    target_compile_options(stxlib_syntax_show PRIVATE ${stxlib_test_warnings})
    # stxlib::conv (tests/conv_tests.cpp), one ctest per section, at the
    # machine's level (stxlib_conv_<section>) and on every SIMD tier this
    # machine runs: the same frozen digests through each forced level
    # (stxlib_conv_<section>_<level>). A forced level at or above the
    # machine's repeats the unforced run and is skipped (tests/
    # forced_level.hpp). k1_tiers_identical runs every tier itself against
    # the scalar one, whatever level is selected, so it runs once.
    # stxlib_conv_tests_sections checks this list against the test's table.
    # One process ran them all until 2026-11-29: 15 to 26 minutes per level
    # in the Debug trees.
    set(stxlib_conv_sections field_matches_reference k1_tiers_identical previews_match_field axis_canon
        affine_canon affine_canon_uncached mesh_canon_uncached mesh_canon_fold canon_rows_match_whole projective_canon_mild projective_canon_strong local_recompile longer_axis_first regional_axis_canon line_field
        refusals digest_outputs composited_affine)
    add_test(NAME stxlib_conv_tests_sections COMMAND stxlib_conv_tests --sections ${stxlib_conv_sections})
    # With a sanitizer the slowest sections run in parts (`--shard K/N`;
    # stxlib_conv_<section>_<level>_<K>, then _collect for the shares of
    # exact pixels). ASan's counts (sanitized=) are sized from stxlib#16's
    # TSan times for about 30 s a part (2026-12-02: projective_canon_strong
    # 134 s, composited_affine 102 s, affine_canon_uncached 79 s,
    # mesh_canon_uncached 78 s, regional_axis_canon 70 s,
    # projective_canon_mild 63 s), which ASan's are below. TSan's (tsan=)
    # are larger: with five parts the strong canon still took about 100 s a
    # part on tsan-1 and its vector128 run 65 s on tsan-2, the parts running
    # side by side with the rest of the leg; strong about three times, the
    # rest of the family doubled. But fifteen parts of the strong canon
    # still took 65 s each on the M4, because each part rendered the whole
    # destination and compared only its share. Since then a canon part
    # renders only its own rows (tests/conv_tests.cpp, the file's note; a
    # whole run still renders whole, and canon_rows_match_whole shows the
    # rows have the whole render's bytes in every configuration), so
    # a part costs the whole over the count, plus the cell cache a row no
    # longer shares with its tile's other rows (at most about twice the
    # cell building, by the footprints); regional_axis_canon's large whole
    # render, the reference for its strips, is made once by its _prepare
    # step (PREPARE) instead of in every part, which still compile the large
    # field (a field is not written to a file). The counts below aim at
    # about 30 s a part under TSan on the GitHub runners at the worst
    # cache factor. The NUC runner (four threads of an i7-1165G7) is about
    # twice as slow under TSan: there three parts of the uncached canons
    # took 62 to 87 s each (2026-12-16: affine_canon_uncached up to 87 s,
    # its vector128 part 0; mesh_canon_uncached up to 80 s), so about 260
    # and 240 s whole a level. An uncached part shares nothing with the
    # others, so its cost is the whole over the count: ten and nine parts
    # put one near 26 s there, under 30 s with room for the field each part
    # compiles. regional_axis_canon's parts took 13 to 25 s and keep three;
    # its _prepare step is one process (the whole large render) and took
    # 63 s (scalar) and 94 s (vector128) there, which no part count changes.
    set(stxlib_conv_sanitized_parts projective_canon_strong=4 composited_affine=4 affine_canon_uncached=2
        mesh_canon_uncached=2 regional_axis_canon=3 projective_canon_mild=2)
    set(stxlib_conv_tsan_parts projective_canon_strong=8 composited_affine=8 affine_canon_uncached=10
        mesh_canon_uncached=9 regional_axis_canon=3 projective_canon_mild=4)
    # Every tree runs these sections in parts (STXlib CI budget, no test
    # over a minute, on the web too): whole, a level took 153 to 248 s on
    # the web tree (NUC, 2026-12-23: composited_affine 248 s,
    # projective_canon_strong 243 s, affine_canon_uncached 198 s,
    # mesh_canon_uncached 191 s, regional_axis_canon 185 s,
    # projective_canon_mild 153 s) and 7 to 24 s natively. The counts aim
    # at about 25 s a part there, with a part's field compile on top. The
    # sanitized and TSan counts above stay as measured on their legs.
    # affine_canon (63 to 65 s whole) and mesh_canon_fold (45 to 47 s) in
    # parts too (NUC round 12). composited_affine deals the photograph's
    # canon in bands of rows (tests/conv_tests.cpp).
    set(stxlib_conv_plain_parts projective_canon_strong=11 composited_affine=11 affine_canon_uncached=9
        mesh_canon_uncached=9 regional_axis_canon=8 projective_canon_mild=7 affine_canon=3 mesh_canon_fold=2)
    # A Debug tree runs the slowest sections in parts too: whole, the strong
    # canon took over 60 s a level on the NUC runner (2026-12-16; mild 31 s,
    # composited_affine 34 to over 60 s), so the counts aim at about 20 s a part.
    set(stxlib_conv_debug_parts projective_canon_strong=4 composited_affine=3 projective_canon_mild=2
        affine_canon_uncached=2 mesh_canon_uncached=2 regional_axis_canon=2)
    set(stxlib_conv_debug OFF)
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        set(stxlib_conv_debug ON)
    endif()
    # Every section but k1_tiers_identical once per SIMD level and not also
    # unforced: the machine's own level runs through its forced entry, and a
    # skip means only that the machine lacks the tier (tests/forced_level.hpp).
    foreach(section IN LISTS stxlib_conv_sections)
        set(parts 1)
        foreach(entry IN LISTS stxlib_conv_sanitized_parts)
            if(entry MATCHES "^${section}=([0-9]+)$")
                set(parts ${CMAKE_MATCH_1})
            endif()
        endforeach()
        set(plain 1)
        foreach(entry IN LISTS stxlib_conv_plain_parts)
            if(entry MATCHES "^${section}=([0-9]+)$")
                set(plain ${CMAKE_MATCH_1})
            endif()
        endforeach()
        if(stxlib_conv_debug)
            foreach(entry IN LISTS stxlib_conv_debug_parts)
                if(entry MATCHES "^${section}=([0-9]+)$" AND CMAKE_MATCH_1 GREATER plain)
                    set(plain ${CMAKE_MATCH_1})
                endif()
            endforeach()
        endif()
        set(tsan_parts ${parts})
        foreach(entry IN LISTS stxlib_conv_tsan_parts)
            if(entry MATCHES "^${section}=([0-9]+)$")
                set(tsan_parts ${CMAKE_MATCH_1})
            endif()
        endforeach()
        set(prepare)
        if(section STREQUAL "regional_axis_canon")
            set(prepare PREPARE)
        endif()
        if(section STREQUAL "k1_tiers_identical")
            stxlib_add_sanitizer_shards(stxlib_conv_${section} ${plain} ${parts} TSAN ${tsan_parts} COLLECT ${prepare}
                COMMAND stxlib_conv_tests ${section})
        else()
            foreach(level IN ITEMS scalar vector128 avx2_fma)
                stxlib_add_sanitizer_shards(stxlib_conv_${section}_${level} ${plain} ${parts} TSAN ${tsan_parts} COLLECT ${prepare}
                    COMMAND stxlib_conv_tests ${section} --simd-level ${level})
            endforeach()
        endif()
    endforeach()
    # stxlib::drape (tests/drape_tests.cpp) once per SIMD level this machine
    # runs (stxlib_drape_tests_<level>; a level the machine lacks is skipped,
    # tests/forced_level.hpp). Its tier section runs every tier against the
    # scalar one itself, whatever level is selected.
    foreach(level IN ITEMS scalar vector128 avx2_fma)
        stxlib_add_sanitizer_shards(stxlib_drape_tests_${level} 1 1
            COMMAND stxlib_drape_tests --simd-level ${level})
    endforeach()
    # stxlib::glyphs: the coverage mask against exact areas (tests/
    # glyph_mask_tests.cpp).
    add_executable(stxlib_glyph_mask_tests tests/glyph_mask_tests.cpp)
    target_link_libraries(stxlib_glyph_mask_tests PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_glyph_mask_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_glyph_mask_tests PRIVATE ${stxlib_test_warnings})
    add_test(NAME stxlib_glyph_mask_tests COMMAND stxlib_glyph_mask_tests)
    # stxlib::glyphs: the font reader against fonts the test builds in
    # memory (tests/font_file_tests.cpp).
    add_executable(stxlib_font_file_tests tests/font_file_tests.cpp)
    target_link_libraries(stxlib_font_file_tests PRIVATE stxlib::algorithms)
    target_compile_options(stxlib_font_file_tests PRIVATE ${stxlib_test_warnings})
    stxlib_web_host_files(stxlib_font_file_tests)
    # In 9 parts everywhere: 213 s whole on the web tree (NUC, 2026-12-23;
    # 11 s natively, 109 s on stxlib#16's asan leg). The count is odd: P8
    # opens every fourth changed font through a face, the costly use, and
    # an even count deals those rounds to half the parts (8 parts: 48 s
    # and 8 s, alternately, on the web tree).
    stxlib_add_sanitizer_shards(stxlib_font_file_tests 9 9 COLLECT COMMAND stxlib_font_file_tests)
    # stxlib::glyphs: the hinter against letters the test draws
    # (tests/glyph_hinter_tests.cpp).
    add_executable(stxlib_glyph_hinter_tests tests/glyph_hinter_tests.cpp)
    target_link_libraries(stxlib_glyph_hinter_tests PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_glyph_hinter_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_glyph_hinter_tests PRIVATE ${stxlib_test_warnings})
    add_test(NAME stxlib_glyph_hinter_tests COMMAND stxlib_glyph_hinter_tests)
    # stxlib::glyphs: reading the layout tables (GDEF, GSUB, GPOS), against
    # tables the test writes (tests/glyph_layout_tests.cpp); it reads the
    # internal header.
    add_executable(stxlib_glyph_layout_tests tests/glyph_layout_tests.cpp)
    target_link_libraries(stxlib_glyph_layout_tests PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_glyph_layout_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_glyph_layout_tests PRIVATE ${stxlib_test_warnings})
    add_test(NAME stxlib_glyph_layout_tests COMMAND stxlib_glyph_layout_tests)
    # The glyph rasterizer's speed on a published same-task benchmark
    # (tests/glyph_raster_bench.cpp): one glyph to 8-bit coverage at 10 to
    # 100 px/em. Opt in; built only with the option, never run by ctest. The
    # flags it was built with are printed in its header.
    option(STXLIB_GLYPH_RASTER_BENCH "Build stxlib_glyph_raster_bench (tests/glyph_raster_bench.cpp)" OFF)
    if(STXLIB_GLYPH_RASTER_BENCH)
        add_executable(stxlib_glyph_raster_bench tests/glyph_raster_bench.cpp)
        target_link_libraries(stxlib_glyph_raster_bench PRIVATE stxlib::algorithms)
        target_compile_options(stxlib_glyph_raster_bench PRIVATE ${stxlib_test_warnings})
        string(TOUPPER "${CMAKE_BUILD_TYPE}" stxlib_glyph_bench_config)
        string(JOIN " " stxlib_glyph_bench_options ${stxlib_test_warnings})
        set(stxlib_glyph_bench_flags
            "${CMAKE_BUILD_TYPE}: ${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${stxlib_glyph_bench_config}} ${stxlib_glyph_bench_options}")
        string(REPLACE "\"" "'" stxlib_glyph_bench_flags "${stxlib_glyph_bench_flags}")
        string(STRIP "${stxlib_glyph_bench_flags}" stxlib_glyph_bench_flags)
        target_compile_definitions(stxlib_glyph_raster_bench PRIVATE
            "STXLIB_BENCH_FLAGS=\"${stxlib_glyph_bench_flags}\"")
    endif()
    # stxlib::glyphs: a mask's surface and its turning, against numbers
    # worked out by tools/turn_lattice_oracle.py (tests/glyph_turn_tests.cpp);
    # it reads the internal header.
    add_executable(stxlib_glyph_turn_tests tests/glyph_turn_tests.cpp)
    target_link_libraries(stxlib_glyph_turn_tests PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_glyph_turn_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_glyph_turn_tests PRIVATE ${stxlib_test_warnings})
    add_test(NAME stxlib_glyph_turn_tests COMMAND stxlib_glyph_turn_tests)
    # stxlib::glyphs: the shaper's buffer (tests/glyph_shape_buffer_tests.cpp);
    # it reads the internal header.
    add_executable(stxlib_glyph_shape_buffer_tests tests/glyph_shape_buffer_tests.cpp)
    target_link_libraries(stxlib_glyph_shape_buffer_tests PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_glyph_shape_buffer_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_glyph_shape_buffer_tests PRIVATE ${stxlib_test_warnings})
    add_test(NAME stxlib_glyph_shape_buffer_tests COMMAND stxlib_glyph_shape_buffer_tests)
    # stxlib::glyphs: what the shaper knows of a character
    # (tests/glyph_shape_unicode_tests.cpp); it reads the internal header.
    add_executable(stxlib_glyph_shape_unicode_tests tests/glyph_shape_unicode_tests.cpp)
    target_link_libraries(stxlib_glyph_shape_unicode_tests PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_glyph_shape_unicode_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_glyph_shape_unicode_tests PRIVATE ${stxlib_test_warnings})
    add_test(NAME stxlib_glyph_shape_unicode_tests COMMAND stxlib_glyph_shape_unicode_tests)
    # stxlib::glyphs: shaping, on a font with layout tables built in the
    # test (tests/glyph_shape_tests.cpp).
    add_executable(stxlib_glyph_shape_tests tests/glyph_shape_tests.cpp)
    target_link_libraries(stxlib_glyph_shape_tests PRIVATE stxlib::algorithms)
    target_compile_options(stxlib_glyph_shape_tests PRIVATE ${stxlib_test_warnings})
    add_test(NAME stxlib_glyph_shape_tests COMMAND stxlib_glyph_shape_tests)
    # The block engine (the IC study's phase IC2; tests/ic/engine): the
    # blocks tools/ic_declarations.py generates from the declarations
    # (tests/ic/generated), run by tests/ic/ic_run.cpp in legal and misuse
    # modes against every component with an [engine] table. The ctest runs a
    # bounded run per component; the gate's stated run is
    #   stxlib_ic_run --cases 20000 --gate tests/ic/results/gate_run.json
    # The allocator's component calls stx_minmallocpp directly, which links
    # only where stxlib_state is static. Each minimised failure the runner
    # writes to tests/ic/regressions is a test of its own.
    if(NOT stxlib_web_tests)
        add_library(stxlib_ic_engine STATIC tests/ic/engine/ic_engine.cpp)
        target_include_directories(stxlib_ic_engine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/tests
                                   ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/include)
        target_link_libraries(stxlib_ic_engine PUBLIC stxlib::algorithms)
        target_compile_options(stxlib_ic_engine PRIVATE ${stxlib_test_warnings})
        if(NOT STXLIB_STATE_SHARED)
            target_compile_definitions(stxlib_ic_engine PUBLIC STXLIB_IC_ALLOCATOR)
        endif()
        add_executable(stxlib_ic_run tests/ic/ic_run.cpp)
        target_link_libraries(stxlib_ic_run PRIVATE stxlib_ic_engine)
        target_compile_options(stxlib_ic_run PRIVATE ${stxlib_test_warnings})
        # The bounded run in 13 shards (stxlib_ic_engine_run_0 to _12, `--shard
        # K/N` over the run's cases; tests/ic/ic_run.cpp): whole, it timed out
        # at 180 s on stxlib#16's linux-glibc asan leg once the context and io
        # components came in (STXlib CI budget: no test over a minute). 13 is
        # prime to the run's natural groups (200 cases, legal and misuse, 29
        # components), so each shard takes its share of every component.
        # stxlib_ic_engine_run_partition checks, without running a case, that
        # the shards together hold every case of the run exactly once.
        set(stxlib_ic_engine_shards 13)
        stxlib_add_shards(stxlib_ic_engine_run ${stxlib_ic_engine_shards} stxlib_ic_run --cases 200 --steps 32)
        add_test(NAME stxlib_ic_engine_run_partition
                 COMMAND stxlib_ic_run --cases 200 --steps 32 --check-shards ${stxlib_ic_engine_shards})
        # The engine locks its Mutex slots in whatever order a case draws, in
        # one thread; ThreadSanitizer's lock-order check reads that as a
        # potential deadlock (STXlib CI, 2026-11-23), so it is off here.
        math(EXPR stxlib_ic_engine_last_shard "${stxlib_ic_engine_shards} - 1")
        foreach(shard RANGE ${stxlib_ic_engine_last_shard})
            set_tests_properties(stxlib_ic_engine_run_${shard} PROPERTIES ENVIRONMENT "TSAN_OPTIONS=detect_deadlocks=0")
        endforeach()
        file(GLOB stxlib_ic_regressions CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/ic/regressions/*.cpp)
        foreach(regression IN LISTS stxlib_ic_regressions)
            get_filename_component(regression_name ${regression} NAME_WE)
            add_executable(stxlib_ic_regression_${regression_name} ${regression})
            target_link_libraries(stxlib_ic_regression_${regression_name} PRIVATE stxlib_ic_engine)
            target_compile_options(stxlib_ic_regression_${regression_name} PRIVATE ${stxlib_test_warnings})
            add_test(NAME stxlib_ic_regression_${regression_name} COMMAND stxlib_ic_regression_${regression_name})
        endforeach()
        # The engine under libFuzzer (fuzz/ic_fuzz.cpp): Clang only, off by
        # default; libFuzzer drives coverage, the engine checks.
        option(STXLIB_IC_FUZZ "Build the block engine's libFuzzer driver (Clang)" OFF)
        if(STXLIB_IC_FUZZ)
            add_executable(stxlib_ic_fuzz fuzz/ic_fuzz.cpp)
            target_link_libraries(stxlib_ic_fuzz PRIVATE stxlib_ic_engine)
            target_compile_options(stxlib_ic_fuzz PRIVATE ${stxlib_test_warnings} -fsanitize=fuzzer)
            target_link_options(stxlib_ic_fuzz PRIVATE -fsanitize=fuzzer)
        endif()
    endif()
    # stxlib::glyphs with every check on (src/algorithms/glyphs/
    # glyph_checks.hpp): the glyph sources compiled again with
    # STXLIB_GLYPHS_CHECKS, so that each structure carried from call to call
    # is checked whole at the end of every call, and six of the glyph
    # tests run on them. The objects come before the library in the link,
    # so the library's unchecked ones are not taken.
    file(GLOB stxlib_glyph_sources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/algorithms/glyphs/*.cpp)
    add_library(stxlib_glyphs_checked OBJECT ${stxlib_glyph_sources})
    target_include_directories(stxlib_glyphs_checked PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_features(stxlib_glyphs_checked PRIVATE cxx_std_20)
    target_compile_definitions(stxlib_glyphs_checked PRIVATE STXLIB_GLYPHS_CHECKS)
    target_compile_options(stxlib_glyphs_checked PRIVATE ${stxlib_warnings} -fno-exceptions ${stxlib_frame_pointers})
    foreach(test_name IN ITEMS font_file glyph_hinter glyph_untrusted glyph_shape_buffer glyph_shape glyph_turn)
        add_executable(stxlib_${test_name}_checked_tests tests/${test_name}_tests.cpp $<TARGET_OBJECTS:stxlib_glyphs_checked>)
        target_link_libraries(stxlib_${test_name}_checked_tests PRIVATE stxlib::algorithms)
        target_include_directories(stxlib_${test_name}_checked_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_options(stxlib_${test_name}_checked_tests PRIVATE ${stxlib_test_warnings})
        target_compile_definitions(stxlib_${test_name}_checked_tests PRIVATE STXLIB_GLYPHS_CHECKS_EXPECTED)
        stxlib_web_host_files(stxlib_${test_name}_checked_tests)
        if(test_name STREQUAL "font_file")
            # In 11 parts everywhere, odd as for font_file: 273 s whole on
            # the web tree (NUC, 2026-12-23; 16 s natively, 129 s on
            # stxlib#16's asan leg).
            stxlib_add_sanitizer_shards(stxlib_font_file_checked_tests 11 11 COLLECT
                COMMAND stxlib_font_file_checked_tests)
        else()
            add_test(NAME stxlib_${test_name}_checked_tests COMMAND stxlib_${test_name}_checked_tests)
        endif()
    endforeach()
    # The glyph code's leaves: every symbol its objects leave undefined is
    # STXlib's allocator, lock, error record or requirement failure, or a
    # toolchain helper (tools/check_glyphs_surface.py). The objects are the
    # library's, laid out as the Ninja and Makefile generators do.
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND AND CMAKE_NM AND CMAKE_GENERATOR MATCHES "Ninja|Makefiles")
        set(stxlib_glyphs_surface_options)
        if(stxlib_sanitized)
            list(APPEND stxlib_glyphs_surface_options --sanitized)
        endif()
        if(STXLIB_HOST_FAMILY STREQUAL "emscripten")
            list(APPEND stxlib_glyphs_surface_options --web)
        endif()
        stxlib_python_test(NAME stxlib_glyphs_surface WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_glyphs_surface.py
                    --nm ${CMAKE_NM} --objects ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/stxlib_algorithms.dir
                    --under src/algorithms/glyphs/ ${stxlib_glyphs_surface_options})
    endif()
    # stxlib::glyphs against font tables that are wrong on purpose: what each
    # reader promises of untrusted input, and a bounded search of altered
    # tables (tests/glyph_untrusted_tests.cpp); it reads the internal header
    # of the layout tables.
    add_executable(stxlib_glyph_untrusted_tests tests/glyph_untrusted_tests.cpp)
    target_link_libraries(stxlib_glyph_untrusted_tests PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_glyph_untrusted_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_glyph_untrusted_tests PRIVATE ${stxlib_test_warnings})
    add_test(NAME stxlib_glyph_untrusted_tests COMMAND stxlib_glyph_untrusted_tests)
    # General category and canonical composition (unicode_properties.hpp):
    # every code point against UnicodeData.txt, read by the test's own
    # parser. Not on the web (the file is the host's).
    if(NOT stxlib_web_tests)
        add_executable(stxlib_unicode_properties_tests tests/unicode_properties_tests.cpp)
        target_link_libraries(stxlib_unicode_properties_tests PRIVATE stxlib::algorithms)
        target_compile_options(stxlib_unicode_properties_tests PRIVATE ${stxlib_test_warnings})
        add_test(NAME stxlib_unicode_properties_tests
            COMMAND stxlib_unicode_properties_tests ${CMAKE_CURRENT_SOURCE_DIR}/third_party/unicode-18.0.0/UnicodeData.txt)
    endif()
    # Simple case folding (C7): every code point against CaseFolding.txt,
    # read by the test's own parser; and the committed table is the
    # generator's output for the pinned file.
    add_executable(stxlib_case_folding_tests tests/case_folding_tests.cpp)
    target_link_libraries(stxlib_case_folding_tests PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_case_folding_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_case_folding_tests PRIVATE ${stxlib_test_warnings})
    # Under Node with the js file system the test reads the host's file
    # through NODERAWFS (src/settings.js: Node's file system in place of the
    # in-memory one). WasmFS does its file calls in wasm, with a memory
    # backend at the root (system/lib/wasmfs/wasmfs.cpp, initRootDirectory,
    # at emscripten 6.0.13), and the first WasmFS run could not open the
    # host's file with NODERAWFS set; so there the file is embedded at link
    # time (--embed-file, served by libwasmfs.js's FS.createDataFile) and
    # read at /stxlib_test_data/ (stxlib_web_test_data below).
    set(stxlib_web_embeds OFF)
    if(stxlib_web_tests AND STXLIB_EMSCRIPTEN_FILESYSTEM STREQUAL "wasmfs")
        set(stxlib_web_embeds ON)
    endif()
    set(stxlib_case_folding_data ${CMAKE_CURRENT_SOURCE_DIR}/third_party/unicode-18.0.0/CaseFolding.txt)
    set(stxlib_case_folding_argument ${stxlib_case_folding_data})
    if(stxlib_web_embeds)
        set(stxlib_case_folding_argument /stxlib_test_data/CaseFolding.txt)
        target_link_options(stxlib_case_folding_tests PRIVATE
            "SHELL:--embed-file ${stxlib_case_folding_data}@/stxlib_test_data/CaseFolding.txt")
        set_property(TARGET stxlib_case_folding_tests APPEND PROPERTY LINK_DEPENDS ${stxlib_case_folding_data})
    elseif(stxlib_web_tests)
        target_link_options(stxlib_case_folding_tests PRIVATE "SHELL:-s NODERAWFS=1")
    endif()
    add_test(NAME stxlib_case_folding_tests COMMAND stxlib_case_folding_tests ${stxlib_case_folding_argument})
    set_tests_properties(stxlib_case_folding_tests PROPERTIES TIMEOUT 600)
    # Text layout analysis (include/stxlib/textlayout.hpp). Two programs:
    # the bidirectional algorithm (the lookups against the Unicode files,
    # BidiTest.txt and BidiCharacterTest.txt, and the exact comparison with
    # the reference, tests/reference/bidi_reference.hpp), and line breaking,
    # scripts and the one walk (tests/textlayout_tests.cpp: the tables
    # against the Unicode files, the automaton against the rule chain over
    # every reachable state, LineBreakTest.txt, a bounded fuzz). The
    # conformance files are off the repository: STXLIB_UNICODE_TEST_DATA
    # names their directory, and each test says when one is absent. Not for
    # the web targets (the files are read from the host).
    set(STXLIB_UNICODE_TEST_DATA "" CACHE PATH
        "Directory of BidiTest.txt, BidiCharacterTest.txt and LineBreakTest.txt (Unicode 18.0.0)")
    if(NOT stxlib_web_tests)
        add_executable(stxlib_textlayout_bidi_tests tests/textlayout_bidi_tests.cpp)
        target_link_libraries(stxlib_textlayout_bidi_tests PRIVATE stxlib::algorithms)
        target_include_directories(stxlib_textlayout_bidi_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        target_compile_options(stxlib_textlayout_bidi_tests PRIVATE ${stxlib_test_warnings})
        # In parts (tests/textlayout_bidi_tests.cpp, --part), the bracket
        # sequences to length 6 (about 7.5 million) in 24 shards: one
        # process took 1100 to 1500 s in the Debug trees and 1069 s under TSan
        # (STXlib CI, 2026-11-29), and eight shards took 165 to 170 s each
        # under ASan (rollup-1, 2026-11-30). Each comparison now reuses the
        # library's paragraph and line and runs the reference once per
        # paragraph level, about half the work; 24 shards keep each well
        # under the 60 s test budget. The parts run every property of the whole.
        set(stxlib_bidi_command stxlib_textlayout_bidi_tests ${CMAKE_CURRENT_SOURCE_DIR}/third_party/unicode-18.0.0
            ${STXLIB_UNICODE_TEST_DATA})
        add_test(NAME stxlib_textlayout_bidi_tests COMMAND ${stxlib_bidi_command} --part tables)
        foreach(part IN ITEMS conformance classes random)
            add_test(NAME stxlib_textlayout_bidi_${part} COMMAND ${stxlib_bidi_command} --part ${part})
        endforeach()
        stxlib_add_shards(stxlib_textlayout_bidi_brackets 24 ${stxlib_bidi_command} --part brackets)
        add_executable(stxlib_textlayout_tests tests/textlayout_tests.cpp)
        target_link_libraries(stxlib_textlayout_tests PRIVATE stxlib::algorithms)
        target_include_directories(stxlib_textlayout_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests
                                   ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_options(stxlib_textlayout_tests PRIVATE ${stxlib_test_warnings})
        add_test(NAME stxlib_textlayout_tests
            COMMAND stxlib_textlayout_tests ${CMAKE_CURRENT_SOURCE_DIR}/third_party/unicode-18.0.0 ${STXLIB_UNICODE_TEST_DATA})
        set_tests_properties(stxlib_textlayout_tests PROPERTIES TIMEOUT 1200)
        # What the two objects reach outside themselves
        # (tools/check_textlayout_surface.py; proofs/REPORT.md).
        find_package(Python3 COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND AND CMAKE_NM AND NOT MSVC AND CMAKE_GENERATOR MATCHES "Ninja|Makefiles")
            set(stxlib_textlayout_sanitized)
            if(stxlib_sanitized)
                set(stxlib_textlayout_sanitized --sanitized)
            endif()
            stxlib_python_test(NAME stxlib_textlayout_surface WEIGHT LIGHT
                COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_textlayout_surface.py
                        --nm ${CMAKE_NM} --objects ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/stxlib_algorithms.dir
                        ${stxlib_textlayout_sanitized})
        endif()
        # Speed against SheenBidi and libunibreak and the differences from
        # them: only with both sources named (stx_text's copies); never
        # installed.
        set(STXLIB_SHEENBIDI_DIR "" CACHE PATH "SheenBidi source (Headers/, Source/) for stxlib_textlayout_bench")
        set(STXLIB_LIBUNIBREAK_DIR "" CACHE PATH "libunibreak source (src/) for stxlib_textlayout_bench")
        if(STXLIB_SHEENBIDI_DIR AND STXLIB_LIBUNIBREAK_DIR)
            enable_language(C)
            file(GLOB stxlib_sheenbidi_sources ${STXLIB_SHEENBIDI_DIR}/Source/*.c)
            list(FILTER stxlib_sheenbidi_sources EXCLUDE REGEX "SheenBidi\\.c$")
            add_library(stxlib_sheenbidi_oracle STATIC ${stxlib_sheenbidi_sources})
            target_include_directories(stxlib_sheenbidi_oracle PUBLIC ${STXLIB_SHEENBIDI_DIR}/Headers
                                       PRIVATE ${STXLIB_SHEENBIDI_DIR}/Source)
            add_library(stxlib_libunibreak_oracle STATIC
                ${STXLIB_LIBUNIBREAK_DIR}/src/unibreakbase.c
                ${STXLIB_LIBUNIBREAK_DIR}/src/unibreakdef.c
                ${STXLIB_LIBUNIBREAK_DIR}/src/linebreak.c
                ${STXLIB_LIBUNIBREAK_DIR}/src/linebreakdata.c
                ${STXLIB_LIBUNIBREAK_DIR}/src/linebreakdef.c
                ${STXLIB_LIBUNIBREAK_DIR}/src/eastasianwidthdef.c)
            target_include_directories(stxlib_libunibreak_oracle PUBLIC ${STXLIB_LIBUNIBREAK_DIR}/src)
            add_executable(stxlib_textlayout_bench tests/textlayout_bench.cpp)
            target_link_libraries(stxlib_textlayout_bench PRIVATE stxlib::algorithms stxlib_sheenbidi_oracle
                                  stxlib_libunibreak_oracle)
        endif()
    endif()
    # stxlib::markdown: the CommonMark specification's examples, the tape's
    # form, and the generated tables against the Unicode file, read by the
    # test's own parser (tests/markdown_tests.cpp); and the committed tables
    # are the generator's output for the pinned inputs. Not built for the
    # web tests yet (two data files to embed).
    #
    # The specification's text (CC-BY-SA 4.0, attributed in
    # third_party/commonmark-0.31.2/LICENSE; test data only) is in the tree
    # by the owner's decision of 2026-11-15, so the test runs it everywhere.
    # STXLIB_COMMONMARK_SPEC can name another copy; when no file is there the
    # test runs everything but the specification's examples, and says so.
    set(STXLIB_COMMONMARK_SPEC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/commonmark-0.31.2/spec.txt"
        CACHE FILEPATH "The CommonMark 0.31.2 spec.txt for stxlib_markdown_tests")
    set(stxlib_commonmark_argument -)
    if(EXISTS "${STXLIB_COMMONMARK_SPEC}")
        set(stxlib_commonmark_argument "${STXLIB_COMMONMARK_SPEC}")
    else()
        message(STATUS "STXlib: no CommonMark specification at ${STXLIB_COMMONMARK_SPEC}; "
                       "stxlib_markdown_tests runs without its examples")
    endif()
    if(NOT stxlib_web_tests)
        add_executable(stxlib_markdown_tests tests/markdown_tests.cpp)
        target_link_libraries(stxlib_markdown_tests PRIVATE stxlib::algorithms)
        target_include_directories(stxlib_markdown_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_options(stxlib_markdown_tests PRIVATE ${stxlib_test_warnings})
        add_test(NAME stxlib_markdown_tests
            COMMAND stxlib_markdown_tests
                    ${stxlib_commonmark_argument}
                    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/unicode-18.0.0/UnicodeData.txt)
        set_tests_properties(stxlib_markdown_tests PROPERTIES TIMEOUT 600)
        find_package(Python3 COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            stxlib_python_test(NAME stxlib_markdown_tables WEIGHT LIGHT
                COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_markdown_tables.py --check)
        endif()
    endif()
    # calendar_tests' reference is std::chrono's year_month_day, whose libc++
    # civil-from-days adds a negative int to an unsigned month by design
    # (__chrono/year_month_day.h:88, LLVM 23.1.7: -9 converted to unsigned,
    # then 10 + 4294967287 wrapping to 1). The sign-change and unsigned-wrap
    # checks are off for the test's translation unit only; calendar.cpp in
    # the library keeps every integer check.
    if(STXLIB_INTEGER_CHECKS)
        target_compile_options(stxlib_calendar_tests PRIVATE
            -fno-sanitize=implicit-integer-sign-change,unsigned-integer-overflow)
    endif()

    # math_tests checks frozen output hashes, so a flag that changes any bit
    # fails it. The Dekker build compiles its own copies of the kernels with
    # the no-FMA exact product forced and must give the same bits: the
    # cross-architecture determinism evidence on an FMA machine. Its kernel
    # objects define the library's math symbols, so the linker never pulls
    # the library's own math objects into it. `--exhaustive` and `--bench`
    # stay out of ctest. From stx_auxlib b6e330a. Each runs as one test per
    # section (tests/math_tests.cpp's table: <test>_<section>): whole, a
    # forced level took over 60 s on GitHub's windows-2022 runner, still in
    # its pow checks at the limit, and 140 s under TSan on the NUC
    # (2026-12-16). Twelve sections, each family's float screen apart from
    # its double checks, put a part near a twelfth of that, about 5 to 15 s
    # on the Windows runner and well under 30 s under TSan on the NUC, the
    # float screens being the larger parts. stxlib_math_tests_sections checks
    # this list against the test's table.
    set(stxlib_math_sections sincos sincos_reduction sincos_float exp exp_float log log_float pow hypot
        inverse_trig remaining flush)
    if(STXLIB_EXCEPTIONS)
        add_executable(stxlib_math_tests tests/math_tests.cpp)
        add_executable(stxlib_math_dekker_tests tests/math_tests.cpp ${STXLIB_MATH_SOURCES})
        target_compile_definitions(stxlib_math_dekker_tests PRIVATE STXLIB_MATH_DEKKER STXLIB_MATH_VARIANT=native)
        foreach(math_test IN ITEMS stxlib_math_tests stxlib_math_dekker_tests)
            target_link_libraries(${math_test} PRIVATE stxlib::algorithms)
            target_include_directories(${math_test} PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
            # The test's inlined double-double reference (tests/reference/wide.hpp)
            # needs contraction off too: contracted, its own self-check fails.
            target_compile_options(${math_test} PRIVATE ${stxlib_frame_pointers} ${stxlib_math_options})
            # stxlib_math_tests runs once per forced level below where the
            # build dispatches, so not also unforced (tests/forced_level.hpp).
            if(NOT (math_test STREQUAL "stxlib_math_tests" AND STXLIB_MATH_DISPATCH))
                foreach(section IN LISTS stxlib_math_sections)
                    # flush in 2 parts (cases dealt, tests/shard.hpp): 47 and
                    # 54 s whole on the web tree (NUC round 12, 2026-12-23).
                    set(parts 1)
                    if(section STREQUAL "flush")
                        set(parts 2)
                    endif()
                    stxlib_add_sanitizer_shards(${math_test}_${section} ${parts} ${parts} COMMAND ${math_test} ${section})
                endforeach()
            endif()
        endforeach()
        add_test(NAME stxlib_math_tests_sections COMMAND stxlib_math_tests --sections ${stxlib_math_sections})
        # exp2, expm1, log1p, sin and cos (roadmap R1): accuracy against the
        # references, the float screen (with `--exhaustive`, every float: with
        # tools/math/r1_certificate.py the proof of correct rounding) and the
        # fronts' identity with sincos; the Dekker target as for the math tests.
        add_executable(stxlib_math_completion_tests tests/math_completion_tests.cpp)
        add_executable(stxlib_math_completion_dekker_tests tests/math_completion_tests.cpp ${STXLIB_MATH_SOURCES})
        target_compile_definitions(stxlib_math_completion_dekker_tests PRIVATE STXLIB_MATH_DEKKER STXLIB_MATH_VARIANT=native)
        foreach(math_test IN ITEMS stxlib_math_completion_tests stxlib_math_completion_dekker_tests)
            target_link_libraries(${math_test} PRIVATE stxlib::algorithms)
            target_include_directories(${math_test} PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
            target_compile_options(${math_test} PRIVATE ${stxlib_frame_pointers} ${stxlib_math_options})
            add_test(NAME ${math_test} COMMAND ${math_test})
        endforeach()
        # Both paths of the switched kernels (src/algorithms/math/paths.hpp):
        # region.cpp and trig_region.cpp are library kernel sources; the test
        # calls each path by name in the library's variant (v128 where the
        # build dispatches, native otherwise) and, in the Dekker target, in its
        # own copies with Dekker's product; both must print the same hash.
        # `--exhaustive` (every float through the float logarithms) and
        # `--bench` (each path against the other) stay out of ctest.
        add_executable(stxlib_math_region_tests tests/math_region_tests.cpp)
        target_compile_definitions(stxlib_math_region_tests PRIVATE
            STXLIB_MATH_VARIANT=$<IF:$<BOOL:${STXLIB_MATH_DISPATCH}>,v128,native>)
        add_executable(stxlib_math_region_dekker_tests tests/math_region_tests.cpp ${STXLIB_MATH_SOURCES})
        target_compile_definitions(stxlib_math_region_dekker_tests PRIVATE STXLIB_MATH_DEKKER STXLIB_MATH_VARIANT=native)
        foreach(math_test IN ITEMS stxlib_math_region_tests stxlib_math_region_dekker_tests)
            target_link_libraries(${math_test} PRIVATE stxlib::algorithms)
            target_include_directories(${math_test} PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
            target_compile_options(${math_test} PRIVATE ${stxlib_frame_pointers} ${stxlib_math_options})
            # In 3 parts (cases dealt, tests/shard.hpp: each check a case):
            # 54 s each on the web tree (NUC round 12, 2026-12-23).
            stxlib_add_sanitizer_shards(${math_test} 3 3 COMMAND ${math_test})
        endforeach()
        # Every variant on this machine: the forced levels run the same frozen
        # hashes through scalar, v128 and, where the CPU has it, avx2_fma. A
        # forced level above the machine's is skipped: the machine lacks it
        # (tests/forced_level.hpp), as for fft, fft_walk and conv.
        if(STXLIB_MATH_DISPATCH)
            foreach(level IN ITEMS scalar vector128 avx2_fma)
                foreach(section IN LISTS stxlib_math_sections)
                    # flush in 2 parts (cases dealt, tests/shard.hpp).
                    set(parts 1)
                    if(section STREQUAL "flush")
                        set(parts 2)
                    endif()
                    stxlib_add_sanitizer_shards(stxlib_math_tests_${level}_${section} ${parts} ${parts}
                        COMMAND stxlib_math_tests ${section} --simd-level ${level})
                endforeach()
            endforeach()
        endif()
    endif()

    # The sequence tree and RowHeightIndex (src/algorithms/stx_btree/
    # ORDER_STATISTIC_RESEARCH.md §8): the proved properties as tests, and
    # the exhaustive small-scope check at its small scope against the
    # private templates and through the facade (`--scope full` by hand).
    # From stx_auxlib b6e330a.
    foreach(sequence_test IN ITEMS sequence_tree sequence_tree_exhaustive)
        add_executable(stxlib_${sequence_test}_tests tests/stx_btree/${sequence_test}_test.cpp)
        target_link_libraries(stxlib_${sequence_test}_tests PRIVATE stxlib::algorithms)
        target_include_directories(stxlib_${sequence_test}_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_options(stxlib_${sequence_test}_tests PRIVATE ${stxlib_test_warnings})
    endforeach()
    add_test(NAME stxlib_sequence_tree_tests COMMAND stxlib_sequence_tree_tests)
    set_tests_properties(stxlib_sequence_tree_tests PROPERTIES TIMEOUT 60)
    # The exhaustive check in parts under TSan (`--shard K/N`: its 28 items,
    # five start states and the packing cases per configuration, dealt out
    # by index): whole, it took 5 s on GitHub's windows-2022 runner and ran
    # past its 60 s limit under TSan on the NUC (2026-12-16; the run was cut
    # there, so its whole time is not known). Six parts of four or five
    # items keep a part within the 30 s the sanitizer counts aim at for a
    # whole run of up to three minutes there. ASan and the plain trees run
    # it in two (48 s whole on the web tree, NUC round 12, 2026-12-23).
    set(stxlib_sequence_exhaustive_tsan_parts 6)
    set(stxlib_sequence_exhaustive_parts 2)
    stxlib_add_sanitizer_shards(stxlib_sequence_tree_exhaustive_tests ${stxlib_sequence_exhaustive_parts}
        ${stxlib_sequence_exhaustive_parts} TSAN ${stxlib_sequence_exhaustive_tsan_parts}
        COMMAND stxlib_sequence_tree_exhaustive_tests)
    if(stxlib_tsan)
        set(stxlib_sequence_exhaustive_parts ${stxlib_sequence_exhaustive_tsan_parts})
    endif()
    math(EXPR stxlib_sequence_exhaustive_last "${stxlib_sequence_exhaustive_parts} - 1")
    foreach(shard RANGE ${stxlib_sequence_exhaustive_last})
        set_tests_properties(stxlib_sequence_tree_exhaustive_tests_${shard} PROPERTIES TIMEOUT 60)
    endforeach()
    # The fixed-order reductions (src/core/float_reduce.hpp, F5 = 1): the
    # shape by hand and against a restatement, and the pool forms against
    # the serial chunked forms at 1, 2, 3 and 8 threads.
    add_executable(stxlib_float_reduce_tests tests/float_reduce_tests.cpp)
    target_link_libraries(stxlib_float_reduce_tests PRIVATE stxlib::boundary)
    target_include_directories(stxlib_float_reduce_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_float_reduce_tests PRIVATE ${stxlib_test_warnings})
    add_test(NAME stxlib_float_reduce_tests COMMAND stxlib_float_reduce_tests)
    set_tests_properties(stxlib_float_reduce_tests PROPERTIES TIMEOUT 600)

    # The cross-host bit identity (tests/bit_identity.cpp): every module with
    # promised floating-point results hashes its outputs over fixed inputs.
    # The Dekker build compiles its own math kernels with the no-FMA product
    # (as stxlib_math_dekker_tests does) and float_exact's Dekker form, and
    # must print the same lines. Run through tools/compare_bit_identity.py
    # against tests/bit_identity_expected.txt below.
    add_executable(stxlib_bit_identity tests/bit_identity.cpp)
    add_executable(stxlib_bit_identity_dekker tests/bit_identity.cpp ${STXLIB_MATH_SOURCES})
    target_compile_definitions(stxlib_bit_identity_dekker PRIVATE
        STXLIB_MATH_DEKKER STXLIB_MATH_VARIANT=native STXLIB_FLOAT_EXACT_DEKKER)
    foreach(identity IN ITEMS stxlib_bit_identity stxlib_bit_identity_dekker)
        target_link_libraries(${identity} PRIVATE stxlib::algorithms)
        target_include_directories(${identity} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_options(${identity} PRIVATE ${stxlib_test_warnings} ${stxlib_math_options})
    endforeach()
    # The optimisation divergence job's probe (tests/divergence_probe.cpp,
    # tools/divergence/divergence_builds.py): seeded divergences that the job
    # must catch and attribute before it runs the real oracle. Not a ctest;
    # only the job's trees build it.
    option(STXLIB_DIVERGENCE_PROBE "Build stxlib_divergence_probe for tools/divergence/divergence_builds.py" OFF)
    if(STXLIB_DIVERGENCE_PROBE)
        add_executable(stxlib_divergence_probe tests/divergence_probe.cpp)
        target_compile_options(stxlib_divergence_probe PRIVATE ${stxlib_test_warnings})
    endif()

    # The exact floating-point primitives (src/core/float_exact.hpp) against
    # an exact integer reference, with the range checks on; `--exhaustive`
    # by hand (every float for the split, a binade against partners for the
    # float sum and product).
    add_executable(stxlib_float_exact_tests tests/float_exact_tests.cpp)
    target_link_libraries(stxlib_float_exact_tests PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_float_exact_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(stxlib_float_exact_tests PRIVATE STXLIB_FLOAT_CHECKS)
    target_compile_options(stxlib_float_exact_tests PRIVATE ${stxlib_test_warnings} ${stxlib_math_options})
    add_test(NAME stxlib_float_exact_tests COMMAND stxlib_float_exact_tests)
    set_tests_properties(stxlib_float_exact_tests PROPERTIES TIMEOUT 600)

    # The unsync ordered map (src/algorithms/stx_btree/unsync_map.hpp)
    # against std::map with every structural invariant checked after each
    # phase, on both page allocators, plus refused insertions. From
    # stx_auxlib b6e330a.
    add_executable(stxlib_unsync_map_tests tests/stx_btree/unsync_map_test.cpp)
    target_link_libraries(stxlib_unsync_map_tests PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_unsync_map_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_unsync_map_tests PRIVATE ${stxlib_test_warnings})
    # In 3 parts (cases dealt, tests/shard.hpp: each run a case): 59 s
    # whole on the web tree (NUC round 12, 2026-12-23).
    stxlib_add_sanitizer_shards(stxlib_unsync_map_tests 3 3 COMMAND stxlib_unsync_map_tests)
    foreach(shard RANGE 2)
        set_tests_properties(stxlib_unsync_map_tests_${shard} PROPERTIES TIMEOUT 600)
    endforeach()
    # The two-level hash table (src/algorithms/stx_hash/linear_table.hpp):
    # every sequence of five operations on a table of two-entry cells, a
    # crowded start, and the production shape, against a model with the
    # table's invariants checked after each step. Sharded (tests/shard.hpp;
    # owner: no test over a minute). If a shard nears 60 s, raise the shard
    # count, never the limit.
    # The hash table beside std::unordered_map and the ordered map, for the
    # integrator to run by hand (not a ctest: it only measures).
    add_executable(stxlib_hash_bench tests/stx_hash/hash_bench.cpp)
    target_link_libraries(stxlib_hash_bench PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_hash_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_hash_bench PRIVATE ${stxlib_test_warnings})
    # The public maps beside the standard ones (not a ctest: it measures).
    add_executable(stxlib_map_bench tests/stx_hash/map_bench.cpp)
    target_link_libraries(stxlib_map_bench PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_map_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_map_bench PRIVATE ${stxlib_test_warnings})
    add_executable(stxlib_linear_table_tests tests/stx_hash/linear_table_test.cpp)
    target_link_libraries(stxlib_linear_table_tests PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_linear_table_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_linear_table_tests PRIVATE ${stxlib_test_warnings})
    add_executable(stxlib_index_refusal_tests tests/stx_hash/index_refusal_test.cpp)
    target_link_libraries(stxlib_index_refusal_tests PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_index_refusal_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_index_refusal_tests PRIVATE ${stxlib_test_warnings})
    add_test(NAME stxlib_index_refusal_tests COMMAND stxlib_index_refusal_tests)
    set_tests_properties(stxlib_index_refusal_tests PROPERTIES TIMEOUT 60)
    set(STXLIB_LINEAR_TABLE_SHARDS 12)
    stxlib_add_shards(stxlib_linear_table ${STXLIB_LINEAR_TABLE_SHARDS} stxlib_linear_table_tests)
    math(EXPR stxlib_linear_table_last "${STXLIB_LINEAR_TABLE_SHARDS} - 1")
    foreach(stxlib_linear_table_shard RANGE ${stxlib_linear_table_last})
        set_tests_properties(stxlib_linear_table_${stxlib_linear_table_shard} PROPERTIES TIMEOUT 60)
    endforeach()
    # The unsync map at the boundaries of its fill rule (audit of
    # 2026-12-01, proofs/stx_btree_graph.md): every single operation from
    # every state of the small-leaf families, with the structural check and
    # the page count against the tree's nodes after each. Sharded
    # (tests/shard.hpp; owner: no test over a minute): one item a shard. If
    # a shard nears 60 s, split its item, never raise the limit.
    add_executable(stxlib_unsync_map_exhaustive_tests tests/stx_btree/unsync_map_exhaustive_test.cpp)
    target_link_libraries(stxlib_unsync_map_exhaustive_tests PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_unsync_map_exhaustive_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_unsync_map_exhaustive_tests PRIVATE ${stxlib_test_warnings})
    # 64 items: split places, 9 drain families of 6 parts each, the
    # internal merge in 3 parts, the 2 internal takes, 3 text runs and the
    # zero runs.
    set(STXLIB_UNSYNC_MAP_EXHAUSTIVE_SHARDS 64)
    stxlib_add_shards(stxlib_unsync_map_exhaustive ${STXLIB_UNSYNC_MAP_EXHAUSTIVE_SHARDS}
                      stxlib_unsync_map_exhaustive_tests)
    math(EXPR stxlib_unsync_map_exhaustive_last "${STXLIB_UNSYNC_MAP_EXHAUSTIVE_SHARDS} - 1")
    foreach(stxlib_unsync_map_exhaustive_shard RANGE ${stxlib_unsync_map_exhaustive_last})
        set_tests_properties(stxlib_unsync_map_exhaustive_${stxlib_unsync_map_exhaustive_shard}
                             PROPERTIES TIMEOUT 60)
    endforeach()
    # The optimal binary search trees (src/algorithms/stx_btree/
    # optimal_tree.hpp) against the cubic recurrence and, for n <= 8, every
    # tree enumerated; their maps onto multiway nodes (optimal_map.hpp). From
    # stx_auxlib b6e330a. Exact costs are signed __int128 arithmetic, which
    # Clang has, as STXlib is built.
    foreach(optimal_test IN ITEMS optimal_tree optimal_map)
        add_executable(stxlib_btree_${optimal_test}_tests tests/stx_btree/${optimal_test}_test.cpp)
        target_link_libraries(stxlib_btree_${optimal_test}_tests PRIVATE stxlib::algorithms)
        target_include_directories(stxlib_btree_${optimal_test}_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_options(stxlib_btree_${optimal_test}_tests PRIVATE ${stxlib_test_warnings})
        add_test(NAME stxlib_btree_${optimal_test}_tests COMMAND stxlib_btree_${optimal_test}_tests)
        set_tests_properties(stxlib_btree_${optimal_test}_tests PROPERTIES TIMEOUT 600)
    endforeach()
    # The facade against the template it wraps (offset to row, row to
    # offset, set_heights), for the integrator to run by hand; not a ctest.
    add_executable(stxlib_row_height_bench tests/stx_btree/row_height_bench.cpp)
    target_link_libraries(stxlib_row_height_bench PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_row_height_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_row_height_bench PRIVATE ${stxlib_test_warnings})
    # set_heights' allocator calls per call, its time per call and the
    # allocator's share of it at windows of 50, 300 and 1,000 rows (btree
    # audit finding W2), for the integrator to run by hand; not a ctest.
    add_executable(stxlib_set_heights_bench tests/stx_btree/set_heights_bench.cpp)
    target_link_libraries(stxlib_set_heights_bench PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_set_heights_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_set_heights_bench PRIVATE ${stxlib_test_warnings})
    # Range erases of 50, 300 and 1,000 rows: leaf commits and time per call
    # (btree audit finding W1), for the integrator to run by hand; not a
    # ctest.
    add_executable(stxlib_range_erase_bench tests/stx_btree/range_erase_bench.cpp)
    target_link_libraries(stxlib_range_erase_bench PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_range_erase_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_range_erase_bench PRIVATE ${stxlib_test_warnings})

    # Preference Ranked Voting against the reference's own outcomes
    # (tests/reference/prv_cases.txt, made by prv_reference.mjs).
    add_executable(stxlib_voting_tests tests/voting_tests.cpp)
    target_link_libraries(stxlib_voting_tests PRIVATE stxlib::algorithms)
    target_compile_options(stxlib_voting_tests PRIVATE ${stxlib_test_warnings})
    # On the web as the case folding test reads its data: NODERAWFS with the
    # js file system, the file embedded with WasmFS.
    set(stxlib_voting_data ${CMAKE_CURRENT_SOURCE_DIR}/tests/reference/prv_cases.txt)
    set(stxlib_voting_argument ${stxlib_voting_data})
    if(stxlib_web_embeds)
        set(stxlib_voting_argument /stxlib_test_data/prv_cases.txt)
        target_link_options(stxlib_voting_tests PRIVATE
            "SHELL:--embed-file ${stxlib_voting_data}@/stxlib_test_data/prv_cases.txt")
        set_property(TARGET stxlib_voting_tests APPEND PROPERTY LINK_DEPENDS ${stxlib_voting_data})
    elseif(stxlib_web_tests)
        target_link_options(stxlib_voting_tests PRIVATE "SHELL:-s NODERAWFS=1")
    endif()
    add_test(NAME stxlib_voting_tests COMMAND stxlib_voting_tests ${stxlib_voting_argument})

    # stx_fft (include/stxlib/fft.hpp): the three kernels against a direct
    # DFT and the direct half-bin sum, round trip, Parseval, every tier
    # against the scalar tier in one process, refusals and the subnormal
    # rule (tests/fft_tests.cpp); once per forced level, the machine's own
    # among them, as the math tests are (tests/forced_level.hpp).
    add_executable(stxlib_fft_tests tests/fft_tests.cpp)
    target_link_libraries(stxlib_fft_tests PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_fft_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_fft_tests PRIVATE ${stxlib_test_warnings})
    # The memory count after each case (tests/fft_tests.cpp, memory_count)
    # reads stx_minmallocpp's free list where the state has its Emscripten
    # address space.
    if(STXLIB_HOST_FAMILY STREQUAL "emscripten" AND STXLIB_ALLOCATOR STREQUAL "stx_minmallocpp"
       AND STXLIB_MINMALLOCPP_FIXED_REGION STREQUAL "OFF")
        target_compile_definitions(stxlib_fft_tests PRIVATE STXLIB_TESTS_MINMALLOCPP_OS_COUNTS=1)
    endif()
    # In 5 parts a level (cases dealt, tests/shard.hpp): 79 to 90 s a level
    # on the web tree (NUC, 2026-12-23), 5 to 6 s natively.
    foreach(level IN ITEMS scalar vector128 avx2_fma)
        stxlib_add_sanitizer_shards(stxlib_fft_tests_${level} 5 5
            COMMAND stxlib_fft_tests --simd-level ${level})
    endforeach()
    # The PSFT, the plain mode's kernel from N = 16 (tests/fft_walk_tests.cpp):
    # every size to 2^20 against a long-double DFT, round trip and magnitude,
    # the frozen hashes of its exact and fused builds at every walk tier this
    # machine runs, layout invariance, eight threads on one plan, and the
    # const calls' refusals; once per forced level for make()'s choices, the
    # machine's own among them (tests/forced_level.hpp).
    add_executable(stxlib_fft_walk_tests tests/fft_walk_tests.cpp)
    target_link_libraries(stxlib_fft_walk_tests PRIVATE stxlib::algorithms Threads::Threads)
    target_include_directories(stxlib_fft_walk_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_fft_walk_tests PRIVATE ${stxlib_test_warnings})
    # In 4 parts a level (cases dealt, tests/shard.hpp; the frozen hashes
    # over every size are one case): 62 to 68 s a level on the web tree
    # (NUC, 2026-12-23), under 4 s natively.
    foreach(level IN ITEMS scalar vector128 avx2_fma)
        stxlib_add_sanitizer_shards(stxlib_fft_walk_tests_${level} 4 4
            COMMAND stxlib_fft_walk_tests --simd-level ${level})
    endforeach()
    # The benchmark beside BFFT's (tests/fft_bench.cpp), for the integrator
    # to run by hand; not a ctest.
    # tests/fft_fused_kernels.cpp is the fused measuring variant of the
    # kernels (variant.inc with STXLIB_FFT_FUSED), compiled into the
    # benchmark only, never into the library.
    add_executable(stxlib_fft_bench tests/fft_bench.cpp tests/fft_fused_kernels.cpp)
    target_link_libraries(stxlib_fft_bench PRIVATE stxlib::algorithms)
    target_include_directories(stxlib_fft_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_fft_bench PRIVATE ${stxlib_test_warnings})
    # FFTW 3 (double and float) beside the PSFT in the benchmark's walk table,
    # when a prefix holding include/fftw3.h and lib/libfftw3{,f} is named.
    set(STXLIB_FFT_BENCH_FFTW_DIR "" CACHE PATH "FFTW 3 prefix for stxlib_fft_bench's walk table")
    if(STXLIB_FFT_BENCH_FFTW_DIR)
        target_compile_definitions(stxlib_fft_bench PRIVATE STXLIB_FFT_BENCH_FFTW=1)
        target_include_directories(stxlib_fft_bench SYSTEM PRIVATE ${STXLIB_FFT_BENCH_FFTW_DIR}/include)
        target_link_libraries(stxlib_fft_bench PRIVATE ${STXLIB_FFT_BENCH_FFTW_DIR}/lib/libfftw3.a
                              ${STXLIB_FFT_BENCH_FFTW_DIR}/lib/libfftw3f.a)
    endif()
    # BFFT itself as the oracle (tests/fft_bfft_oracle_tests.cpp) and in the
    # benchmark's table, when a BFFT checkout is named. Its kernel headers
    # are compiled from there unchanged, as system headers.
    set(STXLIB_BFFT_ORACLE_DIR "" CACHE PATH "BFFT checkout (src/detail/) for stxlib_fft_bfft_oracle_tests and stxlib_fft_bench")
    if(STXLIB_BFFT_ORACLE_DIR)
        add_executable(stxlib_fft_bfft_oracle_tests tests/fft_bfft_oracle_tests.cpp)
        target_link_libraries(stxlib_fft_bfft_oracle_tests PRIVATE stxlib::algorithms)
        target_include_directories(stxlib_fft_bfft_oracle_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_include_directories(stxlib_fft_bfft_oracle_tests SYSTEM PRIVATE
            ${STXLIB_BFFT_ORACLE_DIR}/src ${STXLIB_BFFT_ORACLE_DIR}/include)
        target_compile_options(stxlib_fft_bfft_oracle_tests PRIVATE ${stxlib_test_warnings})
        add_test(NAME stxlib_fft_bfft_oracle_tests COMMAND stxlib_fft_bfft_oracle_tests)
        target_compile_definitions(stxlib_fft_bench PRIVATE STXLIB_FFT_BENCH_BFFT=1)
        target_include_directories(stxlib_fft_bench SYSTEM PRIVATE
            ${STXLIB_BFFT_ORACLE_DIR}/src ${STXLIB_BFFT_ORACLE_DIR}/include)
    endif()
    # The exhaustive checked-lane run (STXC C2): only in the checked-lane
    # configuration, where it must pass; proofs/REPORT.md "stx_fft lane
    # extents" carries the argument above its cap.
    if(STXLIB_FFT_CHECKED_LANES)
        add_executable(stxlib_fft_checked_lanes_tests tests/fft_checked_lanes_tests.cpp)
        target_link_libraries(stxlib_fft_checked_lanes_tests PRIVATE stxlib::algorithms)
        target_include_directories(stxlib_fft_checked_lanes_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests
                                   ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_options(stxlib_fft_checked_lanes_tests PRIVATE ${stxlib_test_warnings})
        # Sharded (tests/shard.hpp; owner: no test over a minute): the N
        # shards partition the (combination, size) pairs, so all N passing is
        # the whole run. 61 (prime, so prime to a sweep's 15 sizes) spreads
        # the largest sizes evenly. If the slowest shard nears 60 s, raise the
        # shard count, never the limit.
        set(STXLIB_FFT_CHECKED_LANES_SHARDS 61 CACHE STRING "Shards of the exhaustive checked-lane run")
        stxlib_add_shards(stxlib_fft_checked_lanes ${STXLIB_FFT_CHECKED_LANES_SHARDS} stxlib_fft_checked_lanes_tests)
        math(EXPR stxlib_fft_checked_lanes_last "${STXLIB_FFT_CHECKED_LANES_SHARDS} - 1")
        foreach(stxlib_fft_checked_lanes_shard RANGE ${stxlib_fft_checked_lanes_last})
            set_tests_properties(stxlib_fft_checked_lanes_${stxlib_fft_checked_lanes_shard} PROPERTIES TIMEOUT 60)
        endforeach()
    endif()

    # The thread pool against the C original it ports (tests/reference/,
    # PROVENANCE.md): one conformance source, written against the
    # reference's C interface, checks STXlib's AtomicPool (through
    # tests/reference/atomic_pool_adapter.cpp) and the reference itself; both
    # must pass. From stx_auxlib b6e330a.
    if(STXLIB_EXCEPTIONS)
        enable_language(C)
        add_executable(stxlib_thread_pool_conformance
            tests/thread_pool_conformance.cpp tests/reference/atomic_pool_adapter.cpp)
        target_link_libraries(stxlib_thread_pool_conformance PRIVATE stxlib::boundary)
        add_executable(stxlib_thread_pool_reference_conformance
            tests/thread_pool_conformance.cpp tests/reference/atomic_pool.c)
        foreach(conformance IN ITEMS stxlib_thread_pool_conformance stxlib_thread_pool_reference_conformance)
            # core/checked.hpp (the modular marker) and the reference's header.
            target_include_directories(${conformance} PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests/reference)
            target_compile_features(${conformance} PRIVATE cxx_std_20)
            # The reference calls pthreads directly; CLANG64's libc++ uses native
            # Windows threads and supplies no implicit pthread dependency. The
            # msvc target has no pthreads at all: the reference finds
            # tests/reference/windows_pthread/pthread.h (Windows threads under
            # the calls it makes), its own source unchanged.
            if(MINGW)
                target_link_libraries(${conformance} PRIVATE winpthread)
            else()
                target_link_libraries(${conformance} PRIVATE Threads::Threads)
            endif()
            if(WIN32 AND NOT MINGW AND conformance STREQUAL "stxlib_thread_pool_reference_conformance")
                target_include_directories(${conformance} PRIVATE
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/reference/windows_pthread)
            endif()
            add_test(NAME ${conformance} COMMAND ${conformance})
            # A hang detector: a broken claim or lock deadlocks rather than
            # fails. RUN_SERIAL: bound by scheduler latency beside other tests
            # (stx_auxlib's measurement: 88 ms alone, 15 s contended).
            set_tests_properties(${conformance} PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        endforeach()
    endif()

    # Two modules, each with its own copy of stxlib::boundary, release each
    # other's blocks through the one allocator in stxlib_state. Not on
    # Emscripten, where a program is one module.
    if(NOT stxlib_web_tests)
        add_library(stxlib_allocator_two_module_library SHARED tests/allocator_two_module_library.cpp)
        # Each module also links its own copy of stxlib::algorithms, so the
        # SIMD selection is checked as one across them (one_simd_selection).
        target_link_libraries(stxlib_allocator_two_module_library PRIVATE stxlib::boundary stxlib::algorithms)
        target_compile_definitions(stxlib_allocator_two_module_library PRIVATE STXLIB_ALLOCATOR_TWO_MODULE_BUILDING)
        target_compile_options(stxlib_allocator_two_module_library PRIVATE ${stxlib_test_warnings})
        set_target_properties(stxlib_allocator_two_module_library PROPERTIES CXX_VISIBILITY_PRESET hidden)
        add_executable(stxlib_allocator_two_module_tests tests/allocator_two_module_tests.cpp)
        target_link_libraries(stxlib_allocator_two_module_tests PRIVATE stxlib::boundary stxlib::algorithms
                              stxlib_allocator_two_module_library)
        target_compile_options(stxlib_allocator_two_module_tests PRIVATE ${stxlib_test_warnings})
        add_test(NAME stxlib_allocator_two_module_tests COMMAND stxlib_allocator_two_module_tests)

        # The first tagged allocation on eight threads at once
        # (tests/allocator_first_draw_tests.cpp): the per-process tag value
        # is drawn once, by a compare-exchange TSan can see.
        add_executable(stxlib_allocator_first_draw_tests tests/allocator_first_draw_tests.cpp)
        target_link_libraries(stxlib_allocator_first_draw_tests PRIVATE stxlib::boundary Threads::Threads)
        target_compile_options(stxlib_allocator_first_draw_tests PRIVATE ${stxlib_test_warnings})
        add_test(NAME stxlib_allocator_first_draw_tests COMMAND stxlib_allocator_first_draw_tests)

        # A module's unload (tests/allocator_unload_tests.cpp): a library
        # holding its own static stxlib_state is dlopened, allocates, and is
        # dlclosed; under LSan a registry table left behind fails the test.
        # Linux with a static state only (a shared one is linked
        # -z nodelete, so its table stays reachable); CI's linux-glibc job
        # builds it so.
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT STXLIB_STATE_SHARED)
            add_library(stxlib_allocator_unload_library MODULE tests/allocator_unload_library.cpp)
            target_link_libraries(stxlib_allocator_unload_library PRIVATE stxlib::boundary)
            target_compile_options(stxlib_allocator_unload_library PRIVATE ${stxlib_test_warnings})
            set_target_properties(stxlib_allocator_unload_library PROPERTIES CXX_VISIBILITY_PRESET hidden)
            add_executable(stxlib_allocator_unload_tests tests/allocator_unload_tests.cpp)
            target_link_libraries(stxlib_allocator_unload_tests PRIVATE ${CMAKE_DL_LIBS})
            target_compile_options(stxlib_allocator_unload_tests PRIVATE ${stxlib_test_warnings})
            add_dependencies(stxlib_allocator_unload_tests stxlib_allocator_unload_library)
            add_test(NAME stxlib_allocator_unload_tests COMMAND stxlib_allocator_unload_tests
                     $<TARGET_FILE:stxlib_allocator_unload_library>)
        endif()

        # Private modules' ends (tests/private_module_unload_tests.cpp): two
        # separately linked modules, each with its own private state, are
        # loaded together, allocate on several threads (huge blocks
        # included), permit their release and are unloaded, 200 times. Each
        # round must give back every mapping and both thread-exit keys
        # (/proc/self/maps and the pthread key index return to where they
        # were), and LeakSanitizer must find nothing at exit. Linux with a
        # private state (STXLIB_STATE_PRIVATE=ON), either backend.
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND STXLIB_STATE_PRIVATE)
            foreach(stxlib_private_module IN ITEMS first second)
                add_library(stxlib_private_module_${stxlib_private_module} MODULE
                            tests/private_module_unload_library.cpp)
                target_link_libraries(stxlib_private_module_${stxlib_private_module} PRIVATE stxlib::boundary
                                      Threads::Threads)
                target_compile_options(stxlib_private_module_${stxlib_private_module} PRIVATE ${stxlib_test_warnings})
                set_target_properties(stxlib_private_module_${stxlib_private_module} PROPERTIES
                                      CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
            endforeach()
            add_executable(stxlib_private_module_unload_tests tests/private_module_unload_tests.cpp)
            target_link_libraries(stxlib_private_module_unload_tests PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
            target_compile_options(stxlib_private_module_unload_tests PRIVATE ${stxlib_test_warnings})
            add_dependencies(stxlib_private_module_unload_tests stxlib_private_module_first
                             stxlib_private_module_second)
            add_test(NAME stxlib_private_module_unload_tests COMMAND stxlib_private_module_unload_tests
                     $<TARGET_FILE:stxlib_private_module_first> $<TARGET_FILE:stxlib_private_module_second>)
            set_tests_properties(stxlib_private_module_unload_tests PROPERTIES TIMEOUT 60)
        endif()

        # The allocator at process end (the logic review's L-05): a library
        # whose threads allocate until the host stops them, and whose
        # detach-time destructor then allocates on every locking path
        # (tests/allocator_exit_tests.cpp). Sampled over 20 child processes;
        # the first hang ends the run, and the timeout catches any other
        # stall, so a hang fails rather than holding up the suite.
        add_library(stxlib_allocator_exit_library SHARED tests/allocator_exit_library.cpp)
        target_link_libraries(stxlib_allocator_exit_library PRIVATE stxlib::boundary Threads::Threads)
        target_compile_definitions(stxlib_allocator_exit_library PRIVATE STXLIB_ALLOCATOR_EXIT_BUILDING)
        target_compile_options(stxlib_allocator_exit_library PRIVATE ${stxlib_test_warnings})
        set_target_properties(stxlib_allocator_exit_library PROPERTIES CXX_VISIBILITY_PRESET hidden)
        add_executable(stxlib_allocator_exit_tests tests/allocator_exit_tests.cpp)
        target_link_libraries(stxlib_allocator_exit_tests PRIVATE stxlib::boundary stxlib_allocator_exit_library)
        target_compile_options(stxlib_allocator_exit_tests PRIVATE ${stxlib_test_warnings})
        add_test(NAME stxlib_allocator_exit_tests COMMAND stxlib_allocator_exit_tests)
        set_tests_properties(stxlib_allocator_exit_tests PROPERTIES TIMEOUT 300)
    endif()

    # The gates compiled without exceptions: direct calls (A1 design, 6).
    add_executable(stxlib_gate_no_exceptions_tests tests/gate_no_exceptions_tests.cpp)
    target_link_libraries(stxlib_gate_no_exceptions_tests PRIVATE stxlib::boundary)
    target_compile_options(stxlib_gate_no_exceptions_tests PRIVATE ${stxlib_test_warnings} -fno-exceptions)
    add_test(NAME stxlib_gate_no_exceptions_tests COMMAND stxlib_gate_no_exceptions_tests)

    # A traced program gives the answers it gives untraced, and every entry in
    # its trace has its end, through exceptions, longjmp and tail calls.
    if(stxlib_function_trace AND STXLIB_EXCEPTIONS)
        foreach(level IN ITEMS 0 1 2 3)
            add_executable(stxlib_trace_o${level}_tests tests/trace/conformance.cpp)
            target_link_libraries(stxlib_trace_o${level}_tests PRIVATE stxlib::boundary Threads::Threads)
            target_include_directories(stxlib_trace_o${level}_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
            target_compile_options(stxlib_trace_o${level}_tests PRIVATE -O${level} -fstx-trace)
            add_test(NAME stxlib_trace_o${level}_tests COMMAND stxlib_trace_o${level}_tests)
        endforeach()
        add_executable(stxlib_trace_reader_tests tests/trace/reader_tests.cpp)
        target_link_libraries(stxlib_trace_reader_tests PRIVATE stxlib::boundary Threads::Threads)
        target_compile_options(stxlib_trace_reader_tests PRIVATE ${stxlib_test_warnings} -fstx-trace)
        add_test(NAME stxlib_trace_reader_tests COMMAND stxlib_trace_reader_tests)
    endif()

    # Must-end cases, one process each.
    if(STXLIB_EXCEPTIONS)
        add_executable(stxlib_death_tests tests/death_tests.cpp)
        target_link_libraries(stxlib_death_tests PRIVATE stxlib::boundary stxlib::algorithms Threads::Threads)
        target_compile_options(stxlib_death_tests PRIVATE ${stxlib_test_warnings})
        set(stxlib_death_cases
            "callback_throw|stxlib: fail fast: stxlib\\.tests\\.callback: internal_failure.*client callback failed"
            "callback_target_throw|stxlib: fail fast: stxlib\\.tests\\.callback: invalid_argument.*client function failed"
            "reporter|consumer reporter: 17"
            "double_release|stxlib::memory::release: the block is not from memory::allocate"
            "foreign_release|stxlib::memory::release: the block is not from memory::allocate"
            "foreign_release_page|stxlib::memory::release: the block is not from memory::allocate"
            "recursive_lock|stxlib: fail fast: stxlib\\.threads\\.lock: internal_failure.*already holds"
            "foreign_unlock|stxlib: fail fast: stxlib\\.threads\\.lock: internal_failure.*does not hold"
            "recursive_foreign_unlock|stxlib: fail fast: stxlib\\.threads\\.lock: internal_failure.*RecursiveMutex it does not hold"
            "recursive_destroyed_held|stxlib: fail fast: stxlib\\.threads\\.lock: internal_failure.*RecursiveMutex was destroyed while held"
            "unique_unlock_unheld|stxlib: requirement failed: UniqueLock::unlock while it does not hold its mutex"
            "unique_lock_twice|stxlib: requirement failed: UniqueLock::lock while it holds its mutex"
            "unique_wait_unheld|stxlib: requirement failed: ConditionVariable: a wait needs a UniqueLock that holds its mutex"
            "multi_lock_same_mutex|stxlib: requirement failed: MultiLock: one Mutex named twice"
            "atomic_load_order|stxlib: requirement failed: AtomicWord::load: not a load order"
            "stop_callback_null|stxlib: requirement failed: StopCallback: a callback needs a function"
            "view_index|stxlib: requirement failed: View: index out of range"
            "xml_stale_document|stxlib: requirement failed: xml::Document: its storage has read again or been reset"
            "take_failed_value|stxlib: requirement failed: OperationResult::take_value on a failure"
            "vector_index|stxlib: requirement failed: Vector: index out of range"
            "hardened_span_index|ANY"
            "vector_dead_slot|AddressSanitizer: use-after-poison"
            "optional_take|stxlib: requirement failed: Optional::take on an absent value"
            "optional_guarded_copy|stxlib: fail fast: stxlib\\.optional\\.copy: out_of_memory"
            "shared_dereference|stxlib: requirement failed: Shared: dereference of an empty owner"
            "unique_callback_empty_call|stxlib: requirement failed: UniqueCallback: call of an empty callback"
            "take_or_fail_fast|stxlib: fail fast: stxlib\\.tests\\.take: not_found.*no such row"
            "check_or_fail_fast|stxlib: fail fast: stxlib\\.tests\\.check: limit_exceeded.*too many rows"
            "callback_frames|stxlib: frames \\(throw_site\\): stxlib\\.tests\\.outer\\[7,8\\] > stxlib\\.tests\\.callback\\[0,0\\] > stxlib\\.tests\\.inner\\[9,0\\]"
            "callback_frame_texts|stxlib: fail fast: stxlib\\.tests\\.event: invalid_argument.*stxlib: frames \\(throw_site\\): 3:button\\.ok:click\\[0,0\\]#12 > stxlib\\.tests\\.inner\\[9,0\\]"
            "reporter_contract|reporter: console.*reporter: classified 1, message 300, frames 2, kind 3, type (named|none), console ok"
            "reporter_opens_frame|stxlib: requirement failed: a fail-fast reporter opened a shadow frame"
            "reporter_nested|reporter entered.*stxlib: fail fast: stxlib\\.tests\\.callback: internal_failure"
            "reporter_locks_held|reporter: wrote past the held locks"
            "foreign_free|ANY"
            "foreign_delete|ANY"
            "gate_cancelled|stxlib: fail fast: stxlib\\.tests\\.cancel: interrupted.*thread cancellation or pthread_exit"
            "pool_caller_reentry|stxlib: fail fast: stxlib\\.thread_pool\\.run: invalid_argument.*holds the pool")
        # Emscripten's malloc is not known to check a foreign free (dlmalloc,
        # src/settings.js MALLOC; its checks were not read at the pin): the
        # two cases that end in the host's own check are not run there.
        if(stxlib_web_tests)
            list(REMOVE_ITEM stxlib_death_cases "foreign_free|ANY" "foreign_delete|ANY")
        endif()
        foreach(death_case IN LISTS stxlib_death_cases)
            string(FIND "${death_case}" "|" separator)
            string(SUBSTRING "${death_case}" 0 ${separator} case_name)
            math(EXPR expect_start "${separator} + 1")
            string(SUBSTRING "${death_case}" ${expect_start} -1 case_expect)
            add_test(NAME stxlib_death_${case_name}
                COMMAND ${CMAKE_COMMAND}
                    -DPROGRAM=$<TARGET_FILE:stxlib_death_tests>
                    "-DEMULATOR=${stxlib_emulator_text}"
                    -DCASE=${case_name}
                    "-DEXPECT=${case_expect}"
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/death_check.cmake)
        endforeach()
        # A report that blocks hangs rather than fails; the case ends in well
        # under a second when it finishes.
        set_tests_properties(stxlib_death_reporter_locks_held PROPERTIES TIMEOUT 30)
    endif()

    # The stack and address calls inside a fail-fast reporter with allocation
    # refused (tests/reporter_stack_tests.cpp; fail_fast.hpp's contract, A2
    # P0). Its own program: it replaces the global operator new and delete,
    # and on glibc malloc, calloc, realloc and free.
    add_executable(stxlib_reporter_stack_tests tests/reporter_stack_tests.cpp)
    target_link_libraries(stxlib_reporter_stack_tests PRIVATE stxlib::boundary)
    target_compile_options(stxlib_reporter_stack_tests PRIVATE ${stxlib_test_warnings})
    add_test(NAME stxlib_death_reporter_stack_unallocated
        COMMAND ${CMAKE_COMMAND}
            -DPROGRAM=$<TARGET_FILE:stxlib_reporter_stack_tests>
            "-DEMULATOR=${stxlib_emulator_text}"
            -DCASE=reporter_stack_unallocated
            "-DEXPECT=reporter: stack ok, captured [0-9]+, described (yes|no|unsupported), refused "
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/death_check.cmake)

    # Sealed pages, one process each (tests/platform_rest_death_tests.cpp),
    # and the console and exit tasks seen from outside the process
    # (a child process): neither exists on Emscripten.
    if(NOT stxlib_web_tests)
        add_executable(stxlib_platform_rest_death_tests tests/platform_rest_death_tests.cpp)
        target_link_libraries(stxlib_platform_rest_death_tests PRIVATE stxlib::boundary)
        target_compile_options(stxlib_platform_rest_death_tests PRIVATE ${stxlib_test_warnings})
        set(stxlib_platform_rest_death_cases
            "sealed_writable|stxlib: requirement failed: PageBlock::writable: the pages are sealed"
            "sealed_store|ANY")
        foreach(death_case IN LISTS stxlib_platform_rest_death_cases)
            string(FIND "${death_case}" "|" separator)
            string(SUBSTRING "${death_case}" 0 ${separator} case_name)
            math(EXPR expect_start "${separator} + 1")
            string(SUBSTRING "${death_case}" ${expect_start} -1 case_expect)
            add_test(NAME stxlib_platform_rest_death_${case_name}
                COMMAND ${CMAKE_COMMAND}
                    -DPROGRAM=$<TARGET_FILE:stxlib_platform_rest_death_tests>
                    -DCASE=${case_name}
                    "-DEXPECT=${case_expect}"
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/death_check.cmake)
        endforeach()

        # The console and exit tasks, seen from outside the process.
        add_executable(stxlib_console_process_tests tests/console_process_tests.cpp)
        target_link_libraries(stxlib_console_process_tests PRIVATE stxlib::boundary)
        target_compile_options(stxlib_console_process_tests PRIVATE ${stxlib_test_warnings})
        add_test(NAME stxlib_console_process_tests
            COMMAND ${CMAKE_COMMAND}
                -DPROGRAM=$<TARGET_FILE:stxlib_console_process_tests>
                -DWORK=${CMAKE_CURRENT_BINARY_DIR}/console_process_work
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/console_process_check.cmake)
    endif()

    # Throwing, catching and unwinding (tests/exceptions): one program with
    # one expected output, whichever C++ runtime it runs on, so a build on
    # the toolchain's own runtime checks the expectations and a build on
    # STXlib's checks the runtime.
    if(STXLIB_EXCEPTIONS AND NOT WIN32 AND NOT STXLIB_HOST_FAMILY STREQUAL "emscripten")
        add_executable(stxlib_exception_conformance tests/exceptions/conformance.cpp)
        target_link_libraries(stxlib_exception_conformance PRIVATE stxlib::boundary)
        target_compile_options(stxlib_exception_conformance PRIVATE ${stxlib_test_warnings} -fexceptions -frtti)
        set(stxlib_exception_mode stock)
        if(stxlib_own_exceptions)
            set(stxlib_exception_mode all)
        endif()
        add_test(NAME stxlib_exception_all
            COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:stxlib_exception_conformance> -DMODE=${stxlib_exception_mode}
                    -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/tests/exceptions/conformance.expected
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/exceptions/compare.cmake)
        if(stxlib_own_exceptions)
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS tests/exceptions/modes.txt)
            file(STRINGS tests/exceptions/modes.txt stxlib_exception_modes REGEX "^[a-z]")
            foreach(entry IN LISTS stxlib_exception_modes)
                string(REGEX MATCH "^([a-z_]+)[|]([^|]*)[|](.*)$" entry "${entry}")
                add_test(NAME stxlib_exception_${CMAKE_MATCH_1}
                    COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:stxlib_exception_conformance>
                            -DMODE=${CMAKE_MATCH_1} "-DAFTER=${CMAKE_MATCH_2}" "-DREPORT=${CMAKE_MATCH_3}"
                            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/exceptions/compare.cmake)
            endforeach()
        endif()
        # With Objective-C++ (tests/exceptions/objective_c.mm); the expected
        # file is what Apple's own runtime prints.
        if(APPLE AND stxlib_own_exceptions)
            add_executable(stxlib_exception_objective_c tests/exceptions/objective_c.mm)
            set_source_files_properties(tests/exceptions/objective_c.mm PROPERTIES LANGUAGE CXX
                COMPILE_OPTIONS "-x;objective-c++;-fobjc-arc;-fobjc-arc-exceptions;-fno-objc-msgsend-class-selector-stubs")
            target_link_libraries(stxlib_exception_objective_c PRIVATE stxlib::boundary "-framework Foundation" objc)
            target_compile_options(stxlib_exception_objective_c PRIVATE ${stxlib_test_warnings} -fexceptions -frtti)
            add_test(NAME stxlib_exception_objective_c
                COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:stxlib_exception_objective_c> -DMODE=all
                        -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/tests/exceptions/objective_c.expected
                        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/exceptions/compare.cmake)
            add_test(NAME stxlib_exception_objective_c_system
                COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:stxlib_exception_objective_c> -DMODE=system
                        "-DAFTER=" "-DREPORT=nothing in our code catches this"
                        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/exceptions/compare.cmake)
            add_test(NAME stxlib_exception_objective_c_noexcept
                COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:stxlib_exception_objective_c> -DMODE=noexcept
                        "-DAFTER=" "-DREPORT=thrown by another runtime"
                        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/exceptions/compare.cmake)
        endif()
        # The reserve a throw takes when memory has run out, against a model.
        add_executable(stxlib_exception_reserve_tests tests/exceptions/reserve_tests.cpp)
        target_link_libraries(stxlib_exception_reserve_tests PRIVATE stxlib::boundary Threads::Threads)
        target_include_directories(stxlib_exception_reserve_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_options(stxlib_exception_reserve_tests PRIVATE ${stxlib_test_warnings})
        add_test(NAME stxlib_exception_reserve_tests COMMAND stxlib_exception_reserve_tests)
    endif()

    # Two modules, one state (tests/two_module_tests.cpp): a shared library
    # with its own hidden copy of the boundary, and an executable with
    # another; an exception thrown in the executable unwinds a frame opened
    # in the library.
    if(STXLIB_STATE_SHARED AND STXLIB_EXCEPTIONS)
        add_library(stxlib_test_library SHARED tests/two_module_library.cpp)
        target_link_libraries(stxlib_test_library PRIVATE stxlib::boundary)
        target_compile_definitions(stxlib_test_library PRIVATE STXLIB_TEST_LIBRARY_BUILDING)
        target_compile_options(stxlib_test_library PRIVATE ${stxlib_test_warnings})
        set_target_properties(stxlib_test_library PROPERTIES
            CXX_VISIBILITY_PRESET hidden
            VISIBILITY_INLINES_HIDDEN ON)
        add_executable(stxlib_two_module_tests tests/two_module_tests.cpp)
        target_link_libraries(stxlib_two_module_tests PRIVATE stxlib_test_library stxlib::boundary)
        target_compile_options(stxlib_two_module_tests PRIVATE ${stxlib_test_warnings})
        add_test(NAME stxlib_two_module_tests COMMAND stxlib_two_module_tests)
    endif()

    # Proof harness: UTF-8 checks, exhaustive to length 3 here; length 4 by
    # hand with `stxlib_utf8_exhaustive --scope full` (proofs/REPORT.md).
    add_executable(stxlib_utf8_exhaustive tests/utf8_exhaustive.cpp)
    target_link_libraries(stxlib_utf8_exhaustive PRIVATE stxlib::boundary)
    target_compile_options(stxlib_utf8_exhaustive PRIVATE ${stxlib_test_warnings})
    add_test(NAME stxlib_utf8_exhaustive COMMAND stxlib_utf8_exhaustive)
    set_tests_properties(stxlib_utf8_exhaustive PROPERTIES TIMEOUT 1200)

    # Proof harness: Path's lossless host names (D13 a), exhaustive over the
    # domains tests/path_names_exhaustive.cpp states (proofs/REPORT.md).
    add_executable(stxlib_path_names_exhaustive tests/path_names_exhaustive.cpp)
    target_link_libraries(stxlib_path_names_exhaustive PRIVATE stxlib::boundary)
    target_compile_options(stxlib_path_names_exhaustive PRIVATE ${stxlib_test_warnings})
    # Four shards (tests/shard.hpp): one process took 62 to 78 s in the Debug
    # trees and 180 s under TSan (STXlib CI, 2026-11-29); ten with a
    # sanitizer, where the four took 63 to 74 s each under TSan (stxlib#16).
    # Seven without one: the four took 41 to 49 s each on the web tree (NUC
    # round 12, 2026-12-23).
    stxlib_add_sanitizer_shards(stxlib_path_names_exhaustive 7 10 COMMAND stxlib_path_names_exhaustive)

    # The positive control of stxlib_no_exception_symbols (below): one
    # object compiled with exceptions on purpose, which must show references
    # to the exception runtime. Linked into nothing.
    add_library(stxlib_exception_probe OBJECT tests/exception_probe.cpp)
    target_compile_options(stxlib_exception_probe PRIVATE -fexceptions)

    # The positive control of stxlib_state_static_no_exports (below): one
    # object with a dllexport on purpose, which must carry an export
    # directive. Windows only; linked into nothing.
    if(WIN32 AND NOT STXLIB_STATE_SHARED)
        add_library(stxlib_export_probe OBJECT tests/export_probe.cpp)
        target_compile_options(stxlib_export_probe PRIVATE ${stxlib_test_warnings})
    endif()

    # Proof harness: the platform layer's pure cores (A1 platform-rest):
    # Windows command-line splitting and quoting, the stack line's bounds and
    # the PE reader on damaged headers, exhaustive over the domains
    # tests/platform_rest_exhaustive.cpp states (proofs/REPORT.md).
    add_executable(stxlib_platform_rest_exhaustive tests/platform_rest_exhaustive.cpp)
    target_link_libraries(stxlib_platform_rest_exhaustive PRIVATE stxlib::boundary)
    target_include_directories(stxlib_platform_rest_exhaustive PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(stxlib_platform_rest_exhaustive PRIVATE ${stxlib_test_warnings})
    # Two shards (tests/shard.hpp), W2's quotings made once: one process took
    # 22 to 55 s in the Debug trees and 34 s under TSan (STXlib CI,
    # 2026-11-29).
    stxlib_add_shards(stxlib_platform_rest_exhaustive 2 stxlib_platform_rest_exhaustive)

    # The Windows libc++ recipe's standard flag (tools/windows_libcxx/flags.cmake):
    # clang-cl's spelling becomes the GNU one, and "latest" is refused.
    add_test(NAME stxlib_windows_libcxx_flags
        COMMAND ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/windows_libcxx/test_flags.cmake)

    # The public-header boundary (AGENTS.md): no std:: name, no angle include.
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        stxlib_python_test(NAME stxlib_public_headers WEIGHT HEAVY
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_public_headers.py
                    ${CMAKE_CURRENT_SOURCE_DIR})
        # include/stxlib/prefer.hpp is current, and every public free
        # function is a function object (tools/generate_prefer_header.py).
        stxlib_python_test(NAME stxlib_prefer_header WEIGHT HEAVY
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_prefer_header.py --check
                    --root ${CMAKE_CURRENT_SOURCE_DIR})
        # The governance check (R4; audit B, section 3.16): the standard
        # library rules over STXlib's own sources, and the check's own tests.
        stxlib_python_test(NAME stxlib_std_rules WEIGHT HEAVY
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_std_rules.py
                    --profile stxlib --root ${CMAKE_CURRENT_SOURCE_DIR}
                    # The Windows C library headers and the generated macOS
                    # declarations declare the functions the rules forbid
                    # using; declaring them is their purpose. The Windows C
                    # library itself (src/hosted/windows/libc) defines them:
                    # rand, qsort, atoi, strtok, setlocale and the rest there
                    # are the C library's definitions, not calls.
                    --exclude src/hosted/windows/crt/* --exclude src/hosted/windows/libc/*
                    --exclude src/hosted/macos/api/*
                    ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/include)
        # The globals gate (STXC F4; tools/check_globals.py, shrink-only
        # allowance tools/globals_allowance.txt) and its own tests.
        stxlib_python_test(NAME stxlib_globals WEIGHT HEAVY
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_globals.py
                    --root ${CMAKE_CURRENT_SOURCE_DIR}
                    --allowance ${CMAKE_CURRENT_SOURCE_DIR}/tools/globals_allowance.txt
                    --exclude src/hosted/windows/crt/* --exclude src/hosted/macos/api/*
                    ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/include)
        stxlib_python_test(NAME stxlib_globals_self_test WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_globals_tests.py)
        # The C library's definition check (tools/windows_libcxx/check_crt_headers.py):
        # every _STXLIB_LIBC and _STXLIB_LIBC_POSIX declaration in
        # src/hosted/windows/crt/include is defined once in src/hosted/windows/libc,
        # and the library defines nothing the C++ runtime or libc++ owns.
        stxlib_python_test(NAME stxlib_crt_headers WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/windows_libcxx/check_crt_headers.py)
        # Its readers and findings.
        stxlib_python_test(NAME stxlib_crt_headers_self_test WEIGHT LIGHT
            COMMAND -I -B ${CMAKE_CURRENT_SOURCE_DIR}/tools/windows_libcxx/test_check_crt_headers.py)
        # The cast zone gate (STXC B2 G1; tools/check_casts.py, GUI.Forms'
        # script, zones and shrink-only allowance in tools/cast_zones.toml):
        # outside the host surface and the allocator zone, pointer
        # reinterpretation goes through include/stxlib/casts.hpp. And its
        # own tests.
        stxlib_python_test(NAME stxlib_cast_zones WEIGHT HEAVY
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_casts.py check
                    --config ${CMAKE_CURRENT_SOURCE_DIR}/tools/cast_zones.toml)
        stxlib_python_test(NAME stxlib_cast_zones_self_test WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_casts_tests.py)
        # STXC B4: the cast smell triggers S1-S5; only a smell missing from
        # tools/cast_smells_baseline.txt fails.
        stxlib_python_test(NAME stxlib_cast_smells WEIGHT HEAVY
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/cast_smells.py check
                    --config ${CMAKE_CURRENT_SOURCE_DIR}/tools/cast_zones.toml)
        stxlib_python_test(NAME stxlib_cast_smells_self_test WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/cast_smells_tests.py)
        # The wait-rule gate (STXC-CONC-W; tools/check_wait_rules.py, shrink-only
        # baseline tools/wait_baseline.txt): every blocking wait can be ended
        # by its owner, and no raw blocking I/O outside the io layer's
        # backends. Its own tests beside it.
        stxlib_python_test(NAME stxlib_wait_rules WEIGHT HEAVY
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_wait_rules.py
                    --root ${CMAKE_CURRENT_SOURCE_DIR}
                    --baseline tools/wait_baseline.txt
                    --exclude src/hosted/*/io_*.cpp --exclude src/hosted/io_*.hpp
                    --exclude src/hosted/windows/crt/* --exclude src/hosted/windows/api/include/*
                    --exclude src/hosted/macos/api/*
                    --exclude runtime/*/test/*
                    src include runtime)
        stxlib_python_test(NAME stxlib_wait_rules_self_test WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_wait_rules_tests.py)
        # The thread-needs rule's own tests (tools/check_thread_needs.py; the
        # rule itself runs in a web build without threads, at the end of
        # this file).
        stxlib_python_test(NAME stxlib_thread_needs_self_test WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_thread_needs_tests.py)
        # The lifetimebound gate (roadmap item 12; tools/check_lifetimebound.py,
        # no baseline): a function that returns a view and takes something it
        # could borrow from marks the borrowed parameter STXLIB_LIFETIMEBOUND,
        # deletes its rvalue overload, or says it borrows none. Its own tests
        # beside it.
        stxlib_python_test(NAME stxlib_lifetimebound WEIGHT HEAVY
            COMMAND -I -B ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_lifetimebound.py
                    ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
        stxlib_python_test(NAME stxlib_lifetimebound_self_test WEIGHT LIGHT
            COMMAND -I -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_lifetimebound_tests.py)
        # The optimisation divergence comparator's own tests
        # (tools/divergence/compare_divergence.py): seeded divergences of each
        # class are caught and attributed, the baseline only shrinks.
        stxlib_python_test(NAME stxlib_divergence_comparator_self_test WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/compare_divergence_tests.py)
        # STXC group E: the smell triggers (tools/check_stxc_smells.py, GUI.Forms'
        # script; scope and reviewed verdicts in tools/stxc_smells/): recursion
        # bounds (E1), raw new (E3), implicit constructors (E5), dynamic_cast
        # (E6). Only a new smell, a TODO verdict or a stale line fails.
        stxlib_python_test(NAME stxlib_stxc_smells WEIGHT HEAVY
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_stxc_smells.py
                    --root ${CMAKE_CURRENT_SOURCE_DIR})
        stxlib_python_test(NAME stxlib_stxc_smells_self_test WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_stxc_smells_tests.py)
        # The STXC sweeping passes (tools/stxc_passes/README.md, audit D1
        # and D2): the driver's unit tests and the text passes, which need no
        # build (Python 3.11, tomllib). The clang passes run in CI's
        # linux-glibc job on the Debug build's compile_commands.json.
        stxlib_python_test(NAME stxlib_stxc_passes_tests WEIGHT HEAVY
            COMMAND -I -B -m unittest discover
                    -s ${CMAKE_CURRENT_SOURCE_DIR}/tools/stxc_passes -p test_stxc_passes.py)
        stxlib_python_test(NAME stxlib_stxc_passes_text WEIGHT HEAVY
            COMMAND -I -B ${CMAKE_CURRENT_SOURCE_DIR}/tools/stxc_passes/stxc_passes.py
                    check --text-only)
        stxlib_python_test(NAME stxlib_case_folding_table WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_case_folding.py --check
                    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/unicode-18.0.0/CaseFolding.txt
                    ${CMAKE_CURRENT_SOURCE_DIR}/src/algorithms/case_folding_table.inc
                    ${CMAKE_CURRENT_SOURCE_DIR}/src/algorithms/case_folding_full_table.inc)
        stxlib_python_test(NAME stxlib_textlayout_tables WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_textlayout_tables.py --check
                    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/unicode-18.0.0
                    ${CMAKE_CURRENT_SOURCE_DIR}/src/algorithms/textlayout/textlayout_tables.inc)
        stxlib_python_test(NAME stxlib_std_rules_tool WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_std_rules_tests.py
                    ${CMAKE_CURRENT_SOURCE_DIR})
        # Its whole-text reading against the line-by-line reading it replaced.
        stxlib_python_test(NAME stxlib_std_rules_reading WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_std_rules_reading_tests.py
                    ${CMAKE_CURRENT_SOURCE_DIR})
        # The CI ctest runner's own tests (tools/ci_ctest.py: the per-test
        # watchdog and its multipliers; no ctest run).
        stxlib_python_test(NAME stxlib_ci_ctest_tool WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/ci_ctest_tests.py
                    ${CMAKE_CURRENT_SOURCE_DIR})
        # The glyph surface check's own tests (no nm).
        stxlib_python_test(NAME stxlib_glyphs_surface_tool WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_glyphs_surface_tests.py
                    ${CMAKE_CURRENT_SOURCE_DIR})
        # The outline-atomics link check's own tests (no nm).
        stxlib_python_test(NAME stxlib_outline_atomics_link_tool WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_outline_atomics_tests.py
                    ${CMAKE_CURRENT_SOURCE_DIR})
        # The object surface check on the allocator's component file (every
        # family, no nm).
        stxlib_python_test(NAME stxlib_stx_minmallocpp_surface_tool WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_object_surface_tests.py
                    ${CMAKE_CURRENT_SOURCE_DIR})
        # The behavioural constraint declarations (tools/ic/project.toml;
        # template_harness's tools/ic_declarations.py, kept identical here):
        # every generated output current and every generated check called,
        # then STXlib's own cases (the components IC1 covers, each
        # requirement through its generated check, each message spelled once).
        stxlib_python_test(NAME stxlib_ic_declarations WEIGHT HEAVY
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/ic_declarations.py check
                    --config ${CMAKE_CURRENT_SOURCE_DIR}/tools/ic/project.toml --root ${CMAKE_CURRENT_SOURCE_DIR})
        stxlib_python_test(NAME stxlib_ic_declarations_tool WEIGHT HEAVY
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_ic_declarations_tests.py
                    ${CMAKE_CURRENT_SOURCE_DIR})
        # Recorded model-checker runs discharge only when every run ended as
        # expected and the hashes are current (STXC F2; tools/ic_record_run.py).
        stxlib_python_test(NAME stxlib_ic_model_checks WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/ic_model_checks_tests.py)
        # The FFT straight-line kernels' extent proof (STXC C1): the generated
        # files are the generator's current output, which it emits only after
        # proving every access within its extent; and every planted miss is
        # refused.
        stxlib_python_test(NAME stxlib_fft_walk_generator WEIGHT HEAVY
            COMMAND -I -B ${CMAKE_CURRENT_SOURCE_DIR}/tools/fft/gen_walk_small.py --check)
        stxlib_python_test(NAME stxlib_fft_walk_generator_self_test WEIGHT HEAVY
            COMMAND -I -B ${CMAKE_CURRENT_SOURCE_DIR}/tools/fft/gen_walk_small.py --self-test)
        # The deductions (IC4, tools/ic_deduce.py): current against the
        # declarations and the sources they read.
        stxlib_python_test(NAME stxlib_ic_deductions WEIGHT HEAVY
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/ic_deduce.py check
                    --config ${CMAKE_CURRENT_SOURCE_DIR}/tools/ic/project.toml --root ${CMAKE_CURRENT_SOURCE_DIR})
        # The cross-host bit identity: each run must print the frozen lines
        # (unfrozen items are reported, not failed, until the first freeze).
        # Under Emscripten the program runs under the emulator, named before it.
        set(stxlib_bit_identity_compare -I
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/compare_bit_identity.py
            --expected ${CMAKE_CURRENT_SOURCE_DIR}/tests/bit_identity_expected.txt --run
            ${CMAKE_CROSSCOMPILING_EMULATOR})
        stxlib_python_test(NAME stxlib_bit_identity WEIGHT LIGHT
            COMMAND ${stxlib_bit_identity_compare} $<TARGET_FILE:stxlib_bit_identity>)
        stxlib_python_test(NAME stxlib_bit_identity_dekker WEIGHT LIGHT
            COMMAND ${stxlib_bit_identity_compare} $<TARGET_FILE:stxlib_bit_identity_dekker>)
        if(STXLIB_MATH_DISPATCH)
            foreach(level IN ITEMS scalar vector128 avx2_fma)
                stxlib_python_test(NAME stxlib_bit_identity_${level} WEIGHT LIGHT
                    COMMAND ${stxlib_bit_identity_compare} $<TARGET_FILE:stxlib_bit_identity> --simd-level ${level})
                set_tests_properties(stxlib_bit_identity_${level} PROPERTIES SKIP_RETURN_CODE 77)
            endforeach()
        endif()
        # The compiled zones (D12 a): the tables' reading agrees with the
        # tzdata source's full expansion at every change point, for every
        # name (tools/tzvectors.py; proofs/REPORT.md, batch 3b).
        stxlib_python_test(NAME stxlib_zone_tables WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/tzvectors.py
                    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/tzdata
                    ${CMAKE_CURRENT_SOURCE_DIR}/src/zones/zone_data.inc)
        # No exception machinery in STXlib's objects (notes planning/stages/
        # A3-no-exceptions.md, section 1.5): every object of the library
        # targets is listed with the toolchain's nm, and a reference to the
        # exception runtime fails the test, except in the recorder and the
        # exception-type query while STXLIB_EXCEPTIONS is ON. The probe must
        # show such references, so the scan cannot pass by not seeing them.
        # The object directories are CMake's own (CMakeFiles/<target>.dir), as
        # the Ninja and Makefile generators lay them out.
        if(CMAKE_NM AND CMAKE_GENERATOR MATCHES "Ninja|Makefiles")
            set(stxlib_exception_free_objects)
            foreach(library IN ITEMS stxlib_state stxlib_boundary stxlib_algorithms stxlib_audio stxlib_math_avx2_fma)
                if(TARGET ${library})
                    list(APPEND stxlib_exception_free_objects
                        --objects ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/${library}.dir)
                endif()
            endforeach()
            set(stxlib_exception_allowed)
            if(STXLIB_EXCEPTIONS)
                set(stxlib_exception_allowed --allow exception_shadow.cpp --allow optional_copy.cpp
                    --allow current_exception.cpp)
            endif()
            if(stxlib_own_exceptions)
                # The runtime itself defines them.
                list(APPEND stxlib_exception_allowed --allow entries_ --allow frames_macos.cpp --allow frames_elf.cpp
                    --allow guarded.cpp --allow symbols_itanium.cpp)
            endif()
            if(stxlib_web_own_malloc)
                # operator new throws bad_alloc, and its nothrow forms catch
                # it (new_delete_emscripten.cpp).
                list(APPEND stxlib_exception_allowed --allow web_new_delete_part_)
            endif()
            stxlib_python_test(NAME stxlib_no_exception_symbols WEIGHT LIGHT
                COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_no_exceptions.py
                        --nm ${CMAKE_NM}
                        --probe ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/stxlib_exception_probe.dir
                        ${stxlib_exception_allowed} ${stxlib_exception_free_objects})
        else()
            message(STATUS "STXlib: stxlib_no_exception_symbols not registered (it needs nm and a Ninja or Makefile generator)")
        endif()
        # Every public header family is named by a test of its own
        # (tools/check_header_tests.py; shrink-only allowance
        # tools/header_tests_allowance.txt), and the check's own tests.
        stxlib_python_test(NAME stxlib_header_tests WEIGHT HEAVY
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_header_tests.py
                    --root ${CMAKE_CURRENT_SOURCE_DIR} --allowance tools/header_tests_allowance.txt)
        stxlib_python_test(NAME stxlib_header_tests_tool WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_header_tests_tests.py ${CMAKE_CURRENT_SOURCE_DIR})
        # Every platform and STXlib option a consumer builds has an STXlib CI job
        # that builds it (tools/ci_platforms.txt against .github/workflows), and
        # the check's own tests on scratch trees.
        stxlib_python_test(NAME stxlib_ci_platforms WEIGHT HEAVY
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_ci_platforms.py
                    --root ${CMAKE_CURRENT_SOURCE_DIR} --list tools/ci_platforms.txt)
        stxlib_python_test(NAME stxlib_ci_platforms_tool WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_ci_platforms_tests.py ${CMAKE_CURRENT_SOURCE_DIR})
        # The export directive check's own tests (objects built in memory, every host).
        stxlib_python_test(NAME stxlib_export_directives_tool WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_no_export_directives_tests.py
                    ${CMAKE_CURRENT_SOURCE_DIR})
        # A static stxlib_state exports nothing from the module that links it
        # (Windows: no export directive in its objects' .drectve sections).
        # The probe must carry one, so the scan cannot pass by not seeing them.
        if(WIN32 AND NOT STXLIB_STATE_SHARED AND CMAKE_GENERATOR MATCHES "Ninja|Makefiles")
            stxlib_python_test(NAME stxlib_state_static_no_exports WEIGHT LIGHT
                COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_no_export_directives.py
                        --probe ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/stxlib_export_probe.dir
                        --objects ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/stxlib_state.dir)
        endif()
        # Every Python test says its weight and no two heavy ones run at once
        # (cmake/StxlibPythonTests.cmake; tools/check_test_weights.py reads
        # ctest's own list of this tree's tests). And its own tests.
        stxlib_python_test(NAME stxlib_python_test_weights WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_test_weights.py
                    --ctest ${CMAKE_CTEST_COMMAND} --build ${CMAKE_CURRENT_BINARY_DIR}
                    --python ${Python3_EXECUTABLE})
        stxlib_python_test(NAME stxlib_python_test_weights_tool WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_test_weights_tests.py
                    ${CMAKE_CURRENT_SOURCE_DIR})
    endif()
endif()

# ---- the web without threads --------------------------------------------------
# With STXLIB_EMSCRIPTEN_THREADS OFF no target may be a threaded module: no
# compile or link of any target defined in this file holds -pthread (or
# Emscripten's USE_PTHREADS or SHARED_MEMORY setting), and no program's
# module defines or imports a shared memory (tools/check_web_threads_off.py,
# reading build.ninja and each .wasm). A page embeds such a module without
# cross-origin isolation. The negative control, stxlib_threads_off_probe, is
# built with -pthread on purpose and must be caught by both readings.
if(STXLIB_TESTS AND STXLIB_HOST_FAMILY STREQUAL "emscripten" AND NOT STXLIB_EMSCRIPTEN_THREADS)
    add_executable(stxlib_threads_off_probe tests/threads_off_probe.cpp)
    target_compile_options(stxlib_threads_off_probe PRIVATE ${stxlib_test_warnings} -pthread)
    target_link_options(stxlib_threads_off_probe PRIVATE -pthread)
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND AND CMAKE_GENERATOR MATCHES "Ninja")
        get_property(stxlib_threads_off_all DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
        set(stxlib_threads_off_arguments "")
        foreach(stxlib_threads_off_target IN LISTS stxlib_threads_off_all)
            if(stxlib_threads_off_target STREQUAL "stxlib_threads_off_probe")
                continue()
            endif()
            get_target_property(stxlib_threads_off_type ${stxlib_threads_off_target} TYPE)
            if(NOT stxlib_threads_off_type MATCHES "^(EXECUTABLE|STATIC_LIBRARY|OBJECT_LIBRARY|SHARED_LIBRARY|MODULE_LIBRARY)$")
                continue()
            endif()
            list(APPEND stxlib_threads_off_arguments --target ${stxlib_threads_off_target})
            get_target_property(stxlib_threads_off_excluded ${stxlib_threads_off_target} EXCLUDE_FROM_ALL)
            if(stxlib_threads_off_type STREQUAL "EXECUTABLE" AND NOT stxlib_threads_off_excluded)
                list(APPEND stxlib_threads_off_arguments
                    --wasm "$<TARGET_FILE_DIR:${stxlib_threads_off_target}>/$<TARGET_FILE_BASE_NAME:${stxlib_threads_off_target}>.wasm")
            endif()
        endforeach()
        stxlib_python_test(NAME stxlib_web_threads_off WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_web_threads_off.py
                    --ninja ${CMAKE_BINARY_DIR}/build.ninja ${stxlib_threads_off_arguments})
        stxlib_python_test(NAME stxlib_web_threads_off_probe WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_web_threads_off.py --expect-violation
                    --ninja ${CMAKE_BINARY_DIR}/build.ninja --target stxlib_threads_off_probe
                    --wasm "$<TARGET_FILE_DIR:stxlib_threads_off_probe>/$<TARGET_FILE_BASE_NAME:stxlib_threads_off_probe>.wasm")
    endif()
endif()

# ---- the floating-point flag check ---------------------------------------------
# Rule 1 of the floating-point discipline, checked at configure time:
# -ffp-contract has no predefined macro, so this is the one guard against
# contraction (core/float_discipline.hpp stops a fast-math build itself).
# Every target defined in this file must carry -ffp-contract=off, and no
# target's options and no global flags may hold a flag that undoes the
# discipline (contraction, reassociation, fast-math, or a flush of
# subnormals, which STXlib does in software).
function(stxlib_check_float_flags)
    set(forbidden -ffast-math -Ofast -funsafe-math-optimizations -fassociative-math -freciprocal-math
        -ffinite-math-only -fno-signed-zeros -ffp-contract=fast -ffp-contract=on
        -ffp-contract=fast-honor-pragmas -ffp-model=fast -ffp-model=aggressive -fdenormal-fp-math
        -fdenormal-fp-math-f32 -mdaz-ftz -fcx-limited-range)
    set(global_flags "${CMAKE_C_FLAGS} ${CMAKE_CXX_FLAGS}")
    foreach(config IN ITEMS DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
        string(APPEND global_flags " ${CMAKE_C_FLAGS_${config}} ${CMAKE_CXX_FLAGS_${config}}")
    endforeach()
    separate_arguments(global_list UNIX_COMMAND "${global_flags}")
    foreach(flag IN LISTS global_list)
        foreach(bad IN LISTS forbidden)
            if(flag STREQUAL bad OR flag MATCHES "^${bad}=")
                message(FATAL_ERROR "STXlib floating-point discipline: the global flags hold ${flag} (rule 1)")
            endif()
        endforeach()
    endforeach()
    get_property(targets DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY BUILDSYSTEM_TARGETS)
    set(checked 0)
    foreach(target IN LISTS targets)
        get_target_property(type ${target} TYPE)
        if(type STREQUAL "INTERFACE_LIBRARY" OR type STREQUAL "UTILITY")
            continue()
        endif()
        get_target_property(options ${target} COMPILE_OPTIONS)
        if(NOT options)
            set(options "")
        endif()
        if(NOT "-ffp-contract=off" IN_LIST options)
            message(FATAL_ERROR "STXlib floating-point discipline: ${target} lacks -ffp-contract=off (rule 1)")
        endif()
        foreach(flag IN LISTS options)
            foreach(bad IN LISTS forbidden)
                if(flag STREQUAL bad OR flag MATCHES "^${bad}=")
                    message(FATAL_ERROR "STXlib floating-point discipline: ${target} has ${flag} (rule 1)")
                endif()
            endforeach()
        endforeach()
        math(EXPR checked "${checked} + 1")
    endforeach()
    message(STATUS "STXlib floating-point flags: ${checked} targets checked")
endfunction()
stxlib_check_float_flags()

# ---- the exception flag check ---------------------------------------------------
# STXlib's own code is built without exceptions (AGENTS.md), checked at
# configure time: every library target must end its options with
# -fno-exceptions (the last of -fexceptions and -fno-exceptions wins), and
# the sources of theirs that may add -fexceptions are the recorder, only
# while STXLIB_EXCEPTIONS is ON, and the C++ runtime's allocation functions
# (STXLIB_CXX_RUNTIME_ALLOCATION_SOURCES), in every configuration. With
# STXLIB_EXCEPTIONS OFF, every target defined here must be built without
# exceptions, except the probe that shows the object check can see them.
# stxlib_no_exception_symbols checks the objects themselves.
function(stxlib_check_exception_flags)
    set(libraries stxlib_state stxlib_boundary stxlib_algorithms stxlib_audio)
    foreach(optional IN ITEMS stxlib_math_avx2_fma)
        if(TARGET ${optional})
            list(APPEND libraries ${optional})
        endif()
    endforeach()
    get_property(targets DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY BUILDSYSTEM_TARGETS)
    set(checked 0)
    foreach(target IN LISTS targets)
        get_target_property(type ${target} TYPE)
        if(type STREQUAL "INTERFACE_LIBRARY" OR type STREQUAL "UTILITY")
            continue()
        endif()
        set(library FALSE)
        if(target IN_LIST libraries)
            set(library TRUE)
        endif()
        set(required ${library})
        if(NOT STXLIB_EXCEPTIONS AND NOT target STREQUAL "stxlib_exception_probe")
            set(required TRUE)
        endif()
        if(required)
            get_target_property(options ${target} COMPILE_OPTIONS)
            if(NOT options)
                set(options "")
            endif()
            set(last "")
            foreach(flag IN LISTS options)
                if(flag STREQUAL "-fexceptions" OR flag STREQUAL "-fno-exceptions")
                    set(last "${flag}")
                endif()
            endforeach()
            if(NOT last STREQUAL "-fno-exceptions")
                message(FATAL_ERROR "STXlib exceptions: ${target} is not built with -fno-exceptions")
            endif()
            math(EXPR checked "${checked} + 1")
        endif()
        if(library)
            get_target_property(sources ${target} SOURCES)
            foreach(source IN LISTS sources)
                get_source_file_property(source_options "${source}" COMPILE_OPTIONS)
                if(source_options AND "-fexceptions" IN_LIST source_options
                   AND NOT source IN_LIST STXLIB_CXX_RUNTIME_ALLOCATION_SOURCES)
                    if(NOT STXLIB_EXCEPTIONS OR NOT source IN_LIST STXLIB_EXCEPTION_RECORDER)
                        message(FATAL_ERROR "STXlib exceptions: ${source} in ${target} is built with -fexceptions")
                    endif()
                endif()
            endforeach()
        endif()
    endforeach()
    message(STATUS "STXlib exception flags: ${checked} targets checked")
endfunction()
stxlib_check_exception_flags()

# ---- licences ---------------------------------------------------------------
# The notices of what STXlib compiles into a program, installed at
# share/licenses/stxlib under the names stx's packages already use
# (stx cmake/Stxlib.cmake), so a package that installs STXlib carries them
# and a consumer finds them there (GUI.Forms installs them beside its own:
# its CMakeLists.txt, gui_forms_stx_licenses). stx fetches STXlib with
# FetchContent_MakeAvailable, so these rules run in its install.
# stx_minmallocpp's NOTICE (which carries mimalloc's licence, owner decision
# 2026-11-15) is installed whatever the backend, so a consumer's install
# rule for it holds in every configuration, Emscripten's host backend
# included.
include(GNUInstallDirs)
set(stxlib_licence_directory ${CMAKE_INSTALL_DATADIR}/licenses/stxlib)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/LICENSE DESTINATION ${stxlib_licence_directory})
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/src/algorithms/stx_btree/LICENSE
        DESTINATION ${stxlib_licence_directory} RENAME stx_btree-LICENSE)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/src/algorithms/stx_btree/NOTICE
        DESTINATION ${stxlib_licence_directory} RENAME stx_btree-NOTICE)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/third_party/tzdata/LICENSE
        DESTINATION ${stxlib_licence_directory} RENAME tzdata-LICENSE)
# The Unicode License v3 for the tables generated from CaseFolding.txt and
# UnicodeData.txt (src/algorithms/case_folding_table.inc and
# case_folding_full_table.inc, and src/algorithms/markdown/
# unicode_classes.inc, compiled into stxlib_algorithms in every
# configuration; PROVENANCE.md, M2 C7 and stxlib::markdown).
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/third_party/unicode-18.0.0/LICENSE
        DESTINATION ${stxlib_licence_directory} RENAME unicode-LICENSE)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/src/state/stx_minmallocpp/NOTICE
        DESTINATION ${stxlib_licence_directory} RENAME stx_minmallocpp-NOTICE)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/src/algorithms/glyphs/NOTICE
        DESTINATION ${stxlib_licence_directory} RENAME glyphs-NOTICE)
# stxlib::markdown (compiled into stxlib_algorithms in every configuration):
# its NOTICE carries MD4C's licence, and its table of named character
# references is generated from the HTML Standard's list (PROVENANCE.md). Its
# Unicode tables are covered by unicode-LICENSE above. The CommonMark
# specification's text (third_party/commonmark-0.31.2, CC-BY-SA 4.0) is test
# data: compiled into nothing and not installed.
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/src/algorithms/markdown/NOTICE
        DESTINATION ${stxlib_licence_directory} RENAME markdown-NOTICE)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/third_party/whatwg-entities/LICENSE
        DESTINATION ${stxlib_licence_directory} RENAME whatwg-entities-LICENSE)

# ---- the MSVC target's own startup and C++ runtime (opt-in) -------------------
# x86_64-pc-windows-msvc and aarch64-pc-windows-msvc, compiled by the pinned clang: the startup shim
# (src/hosted/windows_msvc_startup, in place of Microsoft's vcstartup
# objects) and the C++ runtime (src/hosted/windows/msvc_runtime, in place of
# vcruntime). Owner, 2026-11-16 (projects desks/coordinator/
# DECISIONS_2026-11-16.md, "Windows surfaces study and the MSVC runtime").
# OFF by default, and refused on every other target, so nothing changes for
# MinGW or any other host until both are proven on Windows: the startup
# probes and the 17-case conformance suite against vcruntime
# (tools/msvc_runtime/run_conformance.py). Each part is still buildable as
# its own project, as its README says.
option(STXLIB_MSVC_RUNTIME "Build STXlib's startup shim and C++ runtime for the x64 and arm64 MSVC targets (unproven)" OFF)
if(STXLIB_MSVC_RUNTIME)
    if(NOT WIN32 OR MINGW OR NOT CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
        message(FATAL_ERROR "STXLIB_MSVC_RUNTIME is for <x86_64|aarch64>-<pc|stx>-windows-msvc with clang only")
    endif()
    # The runtime's thunks and setjmp are assembly (thunks_<arch>.S,
    # setjmp_<arch>.S); a language is enabled in the highest directory that
    # uses it, as the conformance suite does.
    include("${CMAKE_CURRENT_SOURCE_DIR}/src/hosted/windows/windows_arch.cmake")
    set(CMAKE_ASM_COMPILER_TARGET "${STXLIB_WINDOWS_TRIPLE}")
    enable_language(ASM)
    # The startup shim's probes follow STXlib's own tests switch. They link
    # Microsoft's vcruntime, which cannot serve the stx target's exceptions.
    set(STXLIB_MSVC_STARTUP_TESTS ${STXLIB_TESTS})
    if(STXLIB_WINDOWS_STX_EXCEPTIONS)
        set(STXLIB_MSVC_STARTUP_TESTS OFF)
    endif()
    add_subdirectory(src/hosted/windows_msvc_startup)
    add_subdirectory(src/hosted/windows/msvc_runtime)
    message(STATUS "STXlib MSVC startup shim and C++ runtime: ON (unproven)")
endif()

# ---- the ManagedThread safe-point profile (opt-in) ----------------------------
# The pass plugin content is compiled with (tools/managed_safepoints/
# README.md) and stxlib_managed_profile(target), which applies it
# (cmake/StxlibManagedProfile.cmake). The plugin is built as a project of its
# own against the LLVM of this build's clang (the harness's 23.1.7), with
# that compiler's own standard library: it is loaded into clang, never
# linked into a product. Clang-cl loads no plugins, so there is none for
# Windows; nor for Emscripten or a cross build, whose content compilers are
# not the host clang the plugin is built for. Where the compiler has the
# pass built in (our toolchain packages: tools/managed_safepoints/llvm,
# Windows included) stxlib_managed_profile needs no plugin at all, and the
# plugin is not built.
option(STXLIB_MANAGED_SAFEPOINTS "Build the ManagedThread safe-point pass plugin (stxlib_managed_profile)" OFF)
set(STXLIB_MANAGED_SAFEPOINTS_LLVM_DIR "" CACHE PATH
    "LLVM's CMake package for the plugin (default: lib/cmake/llvm beside the C++ compiler)")
set(STXLIB_MANAGED_SAFEPOINTS_PLUGIN "" CACHE INTERNAL "The managed safe-point pass plugin")
if(STXLIB_MANAGED_SAFEPOINTS)
    set(stxlib_managed_skip "")
    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/StxlibManagedProfile.cmake")
    if(STXLIB_MANAGED_SAFEPOINTS_BUILT_IN)
        set(stxlib_managed_skip "a compiler with the pass built in (no plugin needed)")
    elseif(WIN32)
        set(stxlib_managed_skip "Windows (clang-cl loads no pass plugins; use a toolchain with the pass built in)")
    elseif(STXLIB_HOST_FAMILY STREQUAL "emscripten")
        set(stxlib_managed_skip "Emscripten")
    elseif(CMAKE_CROSSCOMPILING)
        set(stxlib_managed_skip "a cross build")
    elseif(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        set(stxlib_managed_skip "a compiler other than clang")
    endif()
    set(stxlib_managed_llvm_dir "${STXLIB_MANAGED_SAFEPOINTS_LLVM_DIR}")
    if(stxlib_managed_skip STREQUAL "" AND stxlib_managed_llvm_dir STREQUAL "")
        get_filename_component(stxlib_managed_compiler "${CMAKE_CXX_COMPILER}" REALPATH)
        get_filename_component(stxlib_managed_bin "${stxlib_managed_compiler}" DIRECTORY)
        set(stxlib_managed_llvm_dir "${stxlib_managed_bin}/../lib/cmake/llvm")
    endif()
    if(stxlib_managed_skip STREQUAL "" AND NOT EXISTS "${stxlib_managed_llvm_dir}/LLVMConfig.cmake")
        set(stxlib_managed_skip "no LLVMConfig.cmake in ${stxlib_managed_llvm_dir}")
    endif()
    if(STXLIB_MANAGED_SAFEPOINTS_BUILT_IN)
        message(STATUS "STXLIB_MANAGED_SAFEPOINTS: the compiler has the pass built in; stxlib_managed_profile "
                       "uses it, and no plugin is built")
    elseif(NOT stxlib_managed_skip STREQUAL "")
        message(WARNING "STXLIB_MANAGED_SAFEPOINTS: skipped for ${stxlib_managed_skip}; stxlib_managed_profile "
                        "builds content uninstrumented")
    else()
        include(ExternalProject)
        set(stxlib_managed_binary "${CMAKE_CURRENT_BINARY_DIR}/managed_safepoints")
        set(stxlib_managed_plugin
            "${stxlib_managed_binary}/stxlib_managed_safepoints${CMAKE_SHARED_MODULE_SUFFIX}")
        set(stxlib_managed_driver "${stxlib_managed_binary}/managed_safepoints_check${CMAKE_EXECUTABLE_SUFFIX}")
        set(stxlib_managed_arguments
            "-DLLVM_DIR=${stxlib_managed_llvm_dir}"
            "-DCMAKE_BUILD_TYPE=Release"
            "-DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}"
            "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}")
        if(CMAKE_OSX_SYSROOT)
            list(APPEND stxlib_managed_arguments "-DCMAKE_OSX_SYSROOT=${CMAKE_OSX_SYSROOT}")
        endif()
        if(CMAKE_OSX_DEPLOYMENT_TARGET)
            list(APPEND stxlib_managed_arguments "-DCMAKE_OSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}")
        endif()
        # No CMAKE_CXX_FLAGS: STXlib's own (its libc++, sanitizers) must not
        # reach a module loaded into clang.
        ExternalProject_Add(stxlib_managed_safepoints
            SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/tools/managed_safepoints"
            BINARY_DIR "${stxlib_managed_binary}"
            CMAKE_ARGS ${stxlib_managed_arguments}
            BUILD_BYPRODUCTS "${stxlib_managed_plugin}" "${stxlib_managed_driver}"
            INSTALL_COMMAND ""
            BUILD_ALWAYS ON)
        set(STXLIB_MANAGED_SAFEPOINTS_PLUGIN "${stxlib_managed_plugin}" CACHE INTERNAL
            "The managed safe-point pass plugin")
        install(FILES "${stxlib_managed_plugin}" DESTINATION ${CMAKE_INSTALL_LIBDIR}/stxlib)
        if(STXLIB_TESTS)
            file(GLOB stxlib_managed_tests CONFIGURE_DEPENDS
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/managed_safepoints/tests/*.ll")
            foreach(stxlib_managed_test IN LISTS stxlib_managed_tests)
                get_filename_component(stxlib_managed_name "${stxlib_managed_test}" NAME_WE)
                add_test(NAME stxlib_managed_safepoints_${stxlib_managed_name}
                         COMMAND "${stxlib_managed_driver}" "${stxlib_managed_test}")
            endforeach()
            add_test(NAME stxlib_managed_safepoints_clang
                     COMMAND ${CMAKE_COMMAND}
                             "-DCOMPILER=${CMAKE_CXX_COMPILER}"
                             "-DPLUGIN=${stxlib_managed_plugin}"
                             "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tools/managed_safepoints/tests/e2e_content.cpp"
                             "-DOUTPUT=${stxlib_managed_binary}/e2e_content.ll"
                             -P "${CMAKE_CURRENT_SOURCE_DIR}/tools/managed_safepoints/tests/clang_profile.cmake")
        endif()
        message(STATUS "STXlib managed safe-point plugin: ON (LLVM ${stxlib_managed_llvm_dir})")
    endif()
endif()
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/StxlibManagedProfile.cmake")
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/cmake/StxlibManagedProfile.cmake"
              "${CMAKE_CURRENT_SOURCE_DIR}/cmake/StxlibWebMemory.cmake"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/stxlib)

# ---- the thread-needs rule -------------------------------------------------------
# With STXLIB_EMSCRIPTEN_THREADS OFF every registered test program that
# needs threads or a timed wait says so first (tests/threads_available.hpp)
# and skips with the reason: tools/check_thread_needs.py reads the sources of
# each program some test runs (ctest's own listing of this build), from main
# down. Last in this file, after every program is defined. The negative
# control, stxlib_thread_needs_probe (tests/thread_needs_probe.cpp, built
# only on request), starts a thread without saying so; its registration
# names the program without running it, and the check must catch it. Its
# own tests beside it (tests/check_thread_needs_tests.py, in the gates).
if(STXLIB_TESTS AND STXLIB_HOST_FAMILY STREQUAL "emscripten" AND NOT STXLIB_EMSCRIPTEN_THREADS)
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_executable(stxlib_thread_needs_probe EXCLUDE_FROM_ALL tests/thread_needs_probe.cpp)
        target_link_libraries(stxlib_thread_needs_probe PRIVATE stxlib::boundary)
        target_compile_options(stxlib_thread_needs_probe PRIVATE ${stxlib_test_warnings})
        add_test(NAME stxlib_thread_needs_probe_registered
                 COMMAND ${CMAKE_COMMAND} -E echo $<TARGET_FILE:stxlib_thread_needs_probe>)
        get_property(stxlib_thread_needs_all DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
        set(stxlib_thread_needs_lines "")
        set(stxlib_thread_needs_probe_line "")
        foreach(stxlib_thread_needs_target IN LISTS stxlib_thread_needs_all)
            get_target_property(stxlib_thread_needs_type ${stxlib_thread_needs_target} TYPE)
            if(NOT stxlib_thread_needs_type STREQUAL "EXECUTABLE")
                continue()
            endif()
            get_target_property(stxlib_thread_needs_sources ${stxlib_thread_needs_target} SOURCES)
            get_target_property(stxlib_thread_needs_dir ${stxlib_thread_needs_target} SOURCE_DIR)
            set(stxlib_thread_needs_files "")
            foreach(stxlib_thread_needs_source IN LISTS stxlib_thread_needs_sources)
                if(stxlib_thread_needs_source MATCHES "^\\$<")
                    continue()
                endif()
                if(NOT IS_ABSOLUTE "${stxlib_thread_needs_source}")
                    set(stxlib_thread_needs_source "${stxlib_thread_needs_dir}/${stxlib_thread_needs_source}")
                endif()
                string(FIND "${stxlib_thread_needs_source}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/" stxlib_thread_needs_at)
                if(stxlib_thread_needs_at EQUAL 0)
                    string(APPEND stxlib_thread_needs_files "${stxlib_thread_needs_source}|")
                endif()
            endforeach()
            if(stxlib_thread_needs_files STREQUAL "")
                continue()
            endif()
            set(stxlib_thread_needs_line
                "${stxlib_thread_needs_target}\t$<TARGET_FILE:${stxlib_thread_needs_target}>\t${stxlib_thread_needs_files}\n")
            if(stxlib_thread_needs_target STREQUAL "stxlib_thread_needs_probe")
                set(stxlib_thread_needs_probe_line "${stxlib_thread_needs_line}")
            else()
                string(APPEND stxlib_thread_needs_lines "${stxlib_thread_needs_line}")
            endif()
        endforeach()
        file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/thread_needs_programs.txt" CONTENT "${stxlib_thread_needs_lines}")
        file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/thread_needs_probe.txt" CONTENT "${stxlib_thread_needs_probe_line}")
        stxlib_python_test(NAME stxlib_thread_needs WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_thread_needs.py
                    --programs ${CMAKE_BINARY_DIR}/thread_needs_programs.txt
                    --ctest ${CMAKE_CTEST_COMMAND} --build ${CMAKE_BINARY_DIR})
        stxlib_python_test(NAME stxlib_thread_needs_probe WEIGHT LIGHT
            COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_thread_needs.py --expect-violation
                    --programs ${CMAKE_BINARY_DIR}/thread_needs_probe.txt
                    --ctest ${CMAKE_CTEST_COMMAND} --build ${CMAKE_BINARY_DIR})
    endif()
endif()
