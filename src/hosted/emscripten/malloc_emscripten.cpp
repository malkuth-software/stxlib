// The C library's heap on Emscripten, over stx_minmallocpp (src/state/
// stx_minmallocpp): our allocator inside the membrane (the owner,
// 2026-12-15), so that nothing in a web program, C code and Emscripten's own
// runtime included, allocates from another heap. Every program that links
// stxlib_state on the web links with -sMALLOC=none (CMakeLists.txt, an
// interface option of stxlib_state), which leaves Emscripten's libmalloc
// (dlmalloc and system/lib/libc/sbrk.c, tools/system_libs.py at 6.0.13)
// out of the link; this file supplies what that library did:
//
// - malloc, free, calloc, realloc, memalign, aligned_alloc, posix_memalign,
//   valloc, pvalloc and malloc_usable_size, the C and POSIX calls;
// - __libc_malloc, __libc_calloc, __libc_realloc and __libc_free, which
//   musl's own code calls (system/lib/libc/musl/src/include/stdlib.h:
//   locales, atexit, the time zone);
// - emscripten_builtin_malloc, _calloc, _realloc, _memalign and _free,
//   which Emscripten's runtime calls where it must not reach a program's
//   replacement of malloc: each pthread's block (struct, TLS, stack;
//   pthread_create.c), a TLS block of a module other than the main one
//   (emscripten_tls_init.c), a Wasm Worker's stack and TLS
//   (library_wasm_worker.c), mmap's blocks (emscripten_mmap.c), the
//   environment (__environ.c) and the thread profiler; with threads on and
//   off alike;
// - sbrk: the break, which minmallocpp_os_emscripten.cpp takes its address
//   space from. It starts at __heap_base, moves only up, and grows the
//   memory with emscripten_resize_heap, as Emscripten's sbrk.c does; this
//   allocator is its one user. emscripten_get_sbrk_ptr gives the break's
//   word to those that move it themselves: a Wasm Worker build's main
//   thread places its TLS there at start-up (library_wasm_worker.c,
//   emscripten_wasm_worker_main_thread_initialize), and SAFE_HEAP and
//   dynamic linking read it from JavaScript.
//
// The library JavaScript's _malloc and _free (stringToNewUTF8 and the
// rest) are these: Emscripten exports malloc and free from the module when
// a JavaScript function depends on them, and with MALLOC=none the module's
// are this file's. operator new and delete are new_delete_emscripten.cpp's.
//
// Every one of these is a strong definition, so a link that brings
// libmalloc back (a program that sets MALLOC itself, or calls one of
// dlmalloc's own extensions such as mallinfo) fails with duplicate symbols
// (emscripten_builtin_malloc and sbrk are strong in libmalloc too) rather
// than linking two heaps; tests/web_own_malloc_link_tests.py checks the
// link map of a program for any libmalloc member.
//
// Contract, as dlmalloc's at Emscripten 6.0.13 where C leaves a choice: a
// zero-byte request returns a unique block; realloc to zero bytes frees the
// block and returns null; a failed request returns null with errno ENOMEM
// (EINVAL for a bad alignment); every block is aligned to 16 bytes
// (stx_minmallocpp's block_alignment). free of an address that is no live
// block (a second free, or a pointer from nowhere) ends the program: the
// allocator refuses it from its own records without touching the address
// (allocator.hpp), and nothing could be right after it.

#include "stxlib/fail_fast.hpp"
#include "stxlib/web_memory.hpp"

#include "state/stx_minmallocpp/allocator.hpp"
#include "state/stx_minmallocpp/layout.hpp"
#include "state/stx_minmallocpp/os.hpp"

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <emscripten/heap.h>
#include <unistd.h>

extern "C" {
extern unsigned char __heap_base;
}

namespace {

namespace mm = stxlib::stx_minmallocpp;
using stxlib::usize;

// The alignment every block has, and the host page (valloc, pvalloc).
constexpr usize default_alignment = mm::block_alignment;
constexpr usize page_bytes = 65536;

// ---- the break -------------------------------------------------------------------

// Emscripten's sbrk keeps the break at alignof(max_align_t) (sbrk.c,
// SBRK_ALIGNMENT); so does this one, and minmallocpp_os_emscripten.cpp
// sizes its ranges in that unit.
constexpr usize break_alignment = alignof(std::max_align_t);

// The break as an address; 0 until it is first read. Emscripten's own
// code reaches it as a plain word (emscripten_get_sbrk_ptr, below), as it
// did sbrk.c's, so it is a lock-free atomic with a word's layout.
constinit std::atomic<std::uintptr_t> break_at{0};
static_assert(std::atomic<std::uintptr_t>::is_always_lock_free, "the break is a lock-free word");
static_assert(sizeof(std::atomic<std::uintptr_t>) == sizeof(std::uintptr_t) &&
                  alignof(std::atomic<std::uintptr_t>) == alignof(std::uintptr_t),
              "the break has a plain word's layout");

// The break, starting at __heap_base the first time it is read.
[[nodiscard]] std::uintptr_t break_now() noexcept {
    std::uintptr_t now = break_at.load(std::memory_order_acquire);
    if (now != 0) return now;
    std::uintptr_t expected = 0;
    const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(&__heap_base);
    if (break_at.compare_exchange_strong(expected, base, std::memory_order_acq_rel)) return base;
    now = expected;
    return now;
}

// ---- the C calls -----------------------------------------------------------------

[[nodiscard]] bool power_of_two(const usize value) noexcept { return value != 0 && (value & (value - 1)) == 0; }

[[nodiscard]] void* allocate_or_null(const usize bytes, const usize alignment) noexcept {
    const usize at = alignment < default_alignment ? default_alignment : alignment;
    void* const block = mm::allocate(bytes, at);
    if (block == nullptr) errno = ENOMEM;
    return block;
}

// A pointer that is not the start of a live block, handed to free or
// realloc: the caller's defect, which ends the process. The allocator
// refused it and changed nothing, so its state is whole and the report may
// allocate.
[[noreturn]] void not_a_block(const stxlib::Operation operation) noexcept {
    const stxlib::ErrorRecord record = stxlib::ErrorRecord::make(
        stxlib::ErrorKind::invalid_argument, operation,
        stxlib::ErrorDetail{.message = "the pointer is not the start of a live block"});
    stxlib::fail_fast(record);
}

void release_or_stop(void* const block) noexcept {
    if (block == nullptr) return;
    if (mm::release(block) != mm::Release::released) not_a_block("stxlib.web_heap.free");
}

[[nodiscard]] void* zeroed(const usize count, const usize size) noexcept {
    usize bytes = 0;
    if (__builtin_mul_overflow(count, size, &bytes)) {
        errno = ENOMEM;
        return nullptr;
    }
    void* const block = allocate_or_null(bytes, default_alignment);
    if (block != nullptr) std::memset(block, 0, bytes);
    return block;
}

// realloc's rule: a null block allocates; zero bytes frees and answers
// null; a block the allocator can grow or shrink in place stays; otherwise
// a new block takes the smaller of the old usable size and the new size,
// and the old one goes. A failure leaves the old block as it was.
[[nodiscard]] void* resized(void* const block, const usize bytes) noexcept {
    if (block == nullptr) return allocate_or_null(bytes, default_alignment);
    const usize usable = mm::usable_size(block);
    if (usable == 0) not_a_block("stxlib.web_heap.realloc");
    if (bytes == 0) {
        release_or_stop(block);
        return nullptr;
    }
    if (mm::resize_in_place(block, bytes) != 0) return block;
    void* const moved = allocate_or_null(bytes, default_alignment);
    if (moved == nullptr) return nullptr;
    std::memcpy(moved, block, usable < bytes ? usable : bytes);
    release_or_stop(block);
    return moved;
}

// memalign's rule: an alignment that is not a power of two, or is above
// what the allocator meets, is refused with EINVAL.
[[nodiscard]] void* aligned(const usize alignment, const usize bytes) noexcept {
    if (!power_of_two(alignment) || alignment > mm::alignment_limit) {
        errno = EINVAL;
        return nullptr;
    }
    void* const block = allocate_or_null(bytes, alignment);
    return block;
}

} // namespace

extern "C" {

__attribute__((visibility("default"))) void* malloc(const std::size_t bytes) {
    void* const block = allocate_or_null(bytes, default_alignment);
    return block;
}

__attribute__((visibility("default"))) void free(void* const block) { release_or_stop(block); }

__attribute__((visibility("default"))) void* calloc(const std::size_t count, const std::size_t size) {
    void* const block = zeroed(count, size);
    return block;
}

__attribute__((visibility("default"))) void* realloc(void* const block, const std::size_t bytes) {
    void* const result = resized(block, bytes);
    return result;
}

__attribute__((visibility("default"))) void* memalign(const std::size_t alignment, const std::size_t bytes) {
    void* const block = aligned(alignment, bytes);
    return block;
}

__attribute__((visibility("default"))) void* aligned_alloc(const std::size_t alignment, const std::size_t bytes) {
    void* const block = aligned(alignment, bytes);
    return block;
}

__attribute__((visibility("default"))) int posix_memalign(void** const out, const std::size_t alignment,
                                                          const std::size_t bytes) {
    if (!power_of_two(alignment) || alignment % sizeof(void*) != 0 || alignment > mm::alignment_limit) return EINVAL;
    void* const block = mm::allocate(bytes, alignment < default_alignment ? default_alignment : alignment);
    if (block == nullptr) return ENOMEM;
    *out = block;
    return 0;
}

__attribute__((visibility("default"))) void* valloc(const std::size_t bytes) {
    void* const block = aligned(page_bytes, bytes);
    return block;
}

__attribute__((visibility("default"))) void* pvalloc(const std::size_t bytes) {
    if (bytes > SIZE_MAX - (page_bytes - 1)) {
        errno = ENOMEM;
        return nullptr;
    }
    void* const block = aligned(page_bytes, (bytes + page_bytes - 1) & ~(page_bytes - 1));
    return block;
}

__attribute__((visibility("default"))) std::size_t malloc_usable_size(void* const block) {
    if (block == nullptr) return 0;
    const std::size_t bytes = mm::usable_size(block);
    return bytes;
}

// musl's internal names (above).
void* __libc_malloc(const std::size_t bytes) { return malloc(bytes); }
void* __libc_calloc(const std::size_t count, const std::size_t size) { return calloc(count, size); }
void* __libc_realloc(void* const block, const std::size_t bytes) { return realloc(block, bytes); }
void __libc_free(void* const block) { free(block); }

// Emscripten's runtime's names (above, and emscripten/heap.h).
__attribute__((visibility("default"))) void* emscripten_builtin_malloc(const std::size_t bytes) { return malloc(bytes); }
__attribute__((visibility("default"))) void* emscripten_builtin_calloc(const std::size_t count, const std::size_t size) {
    return calloc(count, size);
}
__attribute__((visibility("default"))) void* emscripten_builtin_realloc(void* const block, const std::size_t bytes) {
    return realloc(block, bytes);
}
__attribute__((visibility("default"))) void* emscripten_builtin_memalign(const std::size_t alignment,
                                                                         const std::size_t bytes) {
    return memalign(alignment, bytes);
}
__attribute__((visibility("default"))) void emscripten_builtin_free(void* const block) { free(block); }

// The break (above). sbrk(0) answers it; a positive increment, rounded up
// to the break's alignment, moves it and grows the memory when the new
// break is past the memory's size, answering the old break; (void*)-1 with
// ENOMEM when the memory cannot grow. A negative increment is refused:
// nothing lowers the break (minmallocpp_os_emscripten.cpp relies on it).
// The break's word, set to __heap_base first (the Wasm Worker start-up
// above reads it before any allocation).
__attribute__((visibility("default"))) std::uintptr_t* emscripten_get_sbrk_ptr() {
    static_cast<void>(break_now());
    std::uintptr_t* const word = reinterpret_cast<std::uintptr_t*>(&break_at);
    return word;
}

__attribute__((visibility("default"))) void* sbrk(const std::intptr_t increment) {
    if (increment < 0 || static_cast<usize>(increment) > SIZE_MAX - break_alignment) {
        errno = ENOMEM;
        return reinterpret_cast<void*>(-1);
    }
    const usize grow = (static_cast<usize>(increment) + break_alignment - 1) & ~(break_alignment - 1);
    std::uintptr_t old_break = break_now();
    while (true) {
        if (grow > UINTPTR_MAX - old_break) {
            errno = ENOMEM;
            return reinterpret_cast<void*>(-1);
        }
        const std::uintptr_t new_break = old_break + grow;
        if (new_break > emscripten_get_heap_size() && !emscripten_resize_heap(new_break)) {
            errno = ENOMEM;
            return reinterpret_cast<void*>(-1);
        }
        if (break_at.compare_exchange_weak(old_break, new_break, std::memory_order_acq_rel)) break;
    }
    return reinterpret_cast<void*>(old_break);
}

} // extern "C"

namespace stxlib {

WebMemoryUsage web_memory_usage_t::operator()() const noexcept {
    WebMemoryUsage usage{};
    usage.linear_bytes = static_cast<usize>(__builtin_wasm_memory_size(0)) * 65536;
    usage.break_address = static_cast<usize>(break_now());
    usage.heap_base = static_cast<usize>(reinterpret_cast<std::uintptr_t>(&__heap_base));
#if !defined(STXLIB_MINMALLOCPP_FIXED_REGION)
    const stx_minmallocpp::os::ReserveCounts counts = stx_minmallocpp::os::reserve_counts();
    const usize passed = usage.break_address - usage.heap_base;
    usage.listed_bytes = counts.listed_bytes;
    usage.listed_ranges = counts.listed_ranges;
    usage.held_bytes = passed > counts.listed_bytes ? passed - counts.listed_bytes : 0;
    usage.reserved_bytes = counts.reserved_bytes;
    usage.reservations = counts.reservations;
#endif
    return usage;
}

} // namespace stxlib
