# STXlib under MemorySanitizer on Linux (x86-64 or arm64): an initial cache
# script, not a toolchain file.
#
#   tools/msan/build_instrumented_libcxx.sh <llvm-project source> <prefix>
#   cmake -S . -B build-msan -G Ninja -C cmake/msan-linux.cmake \
#         -DSTXLIB_MSAN_RUNTIME=<prefix>
#   cmake --build build-msan
#   python3 -I tools/ci_ctest.py build-msan msan
#
# MSan reports a branch, a pointer dereference or a system call argument
# that depends on memory no store has written. It is the run-time companion
# of the cond-init trace (tools/stxc_passes/README.md), which reads the
# source for reads a path does not establish: MSan sees the paths the tests
# take, through every alias and escape the trace cannot follow, and none
# that they do not take.
#
# What it needs, and what this file sets:
#
# - Every instruction that touches memory is instrumented, the C++ runtime
#   included: a store inside an uninstrumented libc++ leaves its bytes
#   marked unwritten, and every read of them is a false report. So libc++,
#   libc++abi and libunwind are built with -fsanitize=memory from the same
#   LLVM as the compiler (23.1.7, the pinned toolchain), by
#   tools/msan/build_instrumented_libcxx.sh, and linked from
#   STXLIB_MSAN_RUNTIME with an rpath. The host's libstdc++ or libc++ cannot
#   be used.
# - The C library stays the host's (glibc or musl): MSan's interceptors
#   mark what libc writes (read, recv, stat, getrandom...). STXlib's own
#   raw system calls (futex, gettid, pidfd_open in src/hosted/linux) write
#   no user buffer, so MSan needs no annotation for them; a raw call that
#   one day fills a buffer needs __msan_unpoison on it. With STXlib's own
#   C library (the own-libc study, section 4), MSan joins the static
#   REAL() interception that ASan and TSan need there, and that libc's
#   startup and system-call layer are built uninstrumented as for the
#   others.
# - The allocator is the host's (STXLIB_ALLOCATOR=host, the default in a
#   tree whose flags enable a sanitizer): MSan's allocator marks fresh
#   memory unwritten. stx_minmallocpp's pages come from mmap, which MSan
#   marks as written zeroes, so it would hide what MSan is for.
# - No -ftrivial-auto-var-init: zeroing every local hides every report.
#   The cond-init trace is where placeholder initialisation is judged.
# - MSan cannot share a tree with ASan or TSan; UBSan's checks can join it
#   (they need no shadow memory), but this tree keeps to MSan so its
#   reports stay MSan's.
# - Inline assembly (src/algorithms/math/kernel_support.hpp, simd.cpp) is
#   handled conservatively (clang's default): MSan checks an asm
#   statement's inputs and marks its outputs written, so a value computed
#   in assembly from unwritten memory is reported at the asm, not later.
# - tools/msan/ignorelist.txt is the compile-time list of functions left
#   uninstrumented (fun:...); it is empty, and each entry needs a reason.
#   MSan has no run-time suppression file.
# - GUI.Forms on top needs the same of every library it links that writes
#   memory it reads: Skia, FreeType and HarfBuzz built from source with
#   these flags, and the X11, xcb and Wayland client libraries the host
#   provides (uninstrumented, so either built instrumented or wrapped
#   with __msan_unpoison at the host boundary, src/host/linux). That is
#   the larger part of an MSan GUI.Forms tree; STXlib alone needs none of
#   it.
#
# MULTIPLIERS['msan'] in tools/ci_ctest.py gives each test three times the
# plain budget (MSan with origins runs about 3x slower). No CI leg runs this
# tree yet.

if(NOT DEFINED STXLIB_MSAN_RUNTIME OR STXLIB_MSAN_RUNTIME STREQUAL "")
    message(FATAL_ERROR "cmake/msan-linux.cmake needs -DSTXLIB_MSAN_RUNTIME=<prefix of the instrumented libc++>")
endif()
if(NOT EXISTS "${STXLIB_MSAN_RUNTIME}/include/c++/v1/__config")
    message(FATAL_ERROR "${STXLIB_MSAN_RUNTIME} holds no libc++ headers: run tools/msan/build_instrumented_libcxx.sh")
endif()

set(stxlib_msan_source "${CMAKE_CURRENT_LIST_DIR}/..")
set(stxlib_msan_flags
    "-fsanitize=memory -fsanitize-memory-track-origins=2 -fno-omit-frame-pointer -g"
    " -fsanitize-ignorelist=${stxlib_msan_source}/tools/msan/ignorelist.txt")
string(CONCAT stxlib_msan_flags ${stxlib_msan_flags})
set(stxlib_msan_cxx
    "${stxlib_msan_flags} -stdlib=libc++ -nostdinc++ -isystem ${STXLIB_MSAN_RUNTIME}/include/c++/v1")
set(stxlib_msan_link
    "${stxlib_msan_flags} -stdlib=libc++ -L${STXLIB_MSAN_RUNTIME}/lib -Wl,-rpath,${STXLIB_MSAN_RUNTIME}/lib")

set(CMAKE_C_COMPILER clang CACHE STRING "")
set(CMAKE_CXX_COMPILER clang++ CACHE STRING "")
set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "")
set(CMAKE_EXPORT_COMPILE_COMMANDS ON CACHE BOOL "")
set(CMAKE_C_FLAGS "${stxlib_msan_flags}" CACHE STRING "")
set(CMAKE_CXX_FLAGS "${stxlib_msan_cxx}" CACHE STRING "")
set(CMAKE_EXE_LINKER_FLAGS "${stxlib_msan_link}" CACHE STRING "")
set(CMAKE_SHARED_LINKER_FLAGS "${stxlib_msan_link}" CACHE STRING "")
set(CMAKE_MODULE_LINKER_FLAGS "${stxlib_msan_link}" CACHE STRING "")
set(STXLIB_ALLOCATOR host CACHE STRING "")
