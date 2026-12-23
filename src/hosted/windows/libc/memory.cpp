// The heap's C entries: malloc, calloc, realloc, free, _msize and the
// _aligned_malloc family, over the allocator seam (heap/heap.hpp; the
// backend is stx_minmallocpp by default, README.md "Heap").
//
// A block is the backend's block itself: nothing is stored below or beside
// it. The backend aligns it (malloc's 16 bytes, or the alignment
// _aligned_malloc names), knows its usable size and refuses, from its own
// records, any address that is not the start of one of its live blocks.
// So malloc's and _aligned_malloc's blocks are one kind here: each family's
// release takes the other's blocks too (Learn asks callers not to rely on
// that).
//
// free, realloc and _msize ask the backend before they copy, size or
// release a block. A pointer it refuses (one into a block, a block freed
// already, memory that never came from this heap) is an invalid parameter:
// the process ends by __fastfail before that memory is read or written.
//
// _msize reports the usable size, which can exceed the size asked for
// (Learn: _msize returns the size of the block). realloc keeps a block
// whose usable size holds the new size at a suitable alignment; otherwise
// it allocates, copies the smaller of the old usable size and the new
// size, and releases the old block.
//
// The heap is this image's (as the C library's other state): a block is
// released by the image that allocated it, the rule Microsoft documents for
// separate copies of its static runtime (Learn, "Potential errors passing
// CRT objects across DLL boundaries"). What another image's block does
// depends on the backend (README.md, "Heap").
//
// Failure sets errno to ENOMEM and returns null (C17 7.22.3; Learn). A
// request for zero bytes returns a unique block. realloc of a block to zero
// bytes frees it and returns null, as Microsoft's realloc does.
//
// In an AddressSanitizer build (STXLIB_LIBC_SANITIZER_ALLOCATOR) the five
// plain entries are compiler-rt's and are not defined here; the aligned
// family stays, over the sanitizer's allocator (heap/sanitizer.cpp).

#include "libc_internal.hpp"

#include "heap/heap.hpp"

#include <malloc.h>
#include <string.h>

namespace stxlib::windows_libc {

namespace {

// malloc's alignment on both Windows targets (Learn, "malloc").
constexpr size_t default_alignment = 16;
// Requests above this fail before reaching the heap (Learn, "_HEAP_MAXREQ").
constexpr size_t largest_request = static_cast<size_t>(-1) - 0x1F;

bool is_power_of_two(const size_t value) noexcept {
    const bool result = value != 0 && (value & (value - 1)) == 0;
    return result;
}

size_t effective_alignment(const size_t alignment) noexcept {
    const size_t result = alignment < default_alignment ? default_alignment : alignment;
    return result;
}

// Whose block: the public malloc family's caller (on a ManagedThread, the
// run's arena first) or the C library's own (the process heap's always).
enum class Source : unsigned char {
    caller = 0,
    own = 1,
};

// `size` bytes at `alignment` (a power of two), zeroed when asked. A
// request for zero bytes takes one, so that every block has a usable size.
void* allocate_block(const size_t size, const size_t alignment, const bool zeroed, const Source source) noexcept {
    if (size > largest_request) {
        set_errno(ENOMEM);
        return nullptr;
    }
    const size_t bytes = size == 0 ? 1 : size;
    void* const block = source == Source::caller ? heap::allocate_for_caller(bytes, effective_alignment(alignment))
                                                 : heap::allocate(bytes, effective_alignment(alignment));
    if (block == nullptr) {
        set_errno(ENOMEM);
        return nullptr;
    }
    if (zeroed && size != 0) memset(block, 0, size);
    return block;
}

// The usable size of a block the backend handed out; any other non-null
// pointer ends the process.
size_t checked_size(const void* const block) noexcept {
    const size_t usable = heap::usable_size(block);
    if (usable == 0) invalid_parameter();
    return usable;
}

void release_block(void* const block) noexcept {
    if (block == nullptr) return;
    if (!heap::release(block)) invalid_parameter();
}

size_t size_of(void* const block) noexcept {
    if (block == nullptr) invalid_parameter();
    const size_t usable = checked_size(block);
    return usable;
}

// realloc's rule at any alignment: a null block allocates, size zero
// releases, a size the block's usable bytes hold at a suitable alignment
// keeps it, anything else moves it. The block is checked before it is
// kept, copied or released.
void* resize_block(void* const block, const size_t size, const size_t alignment, const Source source) noexcept {
    if (block == nullptr) {
        void* const fresh = allocate_block(size, alignment, false, source);
        return fresh;
    }
    const size_t usable = checked_size(block);
    if (size == 0) {
        release_block(block);
        return nullptr;
    }
    const uintptr_t address = reinterpret_cast<uintptr_t>(block);
    if (size <= usable && (address & (effective_alignment(alignment) - 1)) == 0) return block;
    void* const moved = allocate_block(size, alignment, false, source);
    if (moved == nullptr) return nullptr;
    const size_t kept = usable < size ? usable : size;
    memcpy(moved, block, kept);
    release_block(block);
    return moved;
}

}  // namespace

#if defined(STXLIB_LIBC_SANITIZER_ALLOCATOR)

// The plain entries are compiler-rt's there, and so are these blocks; it
// knows no arena.
void* own_allocate(const size_t size) noexcept { return malloc(size); }
void* own_zeroed(const size_t count, const size_t size) noexcept { return calloc(count, size); }
void* own_resize(void* const block, const size_t size) noexcept { return realloc(block, size); }
void own_release(void* const block) noexcept { free(block); }

#else

void* own_allocate(const size_t size) noexcept {
    void* const block = allocate_block(size, default_alignment, false, Source::own);
    return block;
}

void* own_zeroed(const size_t count, const size_t size) noexcept {
    if (size != 0 && count > largest_request / size) {
        set_errno(ENOMEM);
        return nullptr;
    }
    void* const block = allocate_block(count * size, default_alignment, true, Source::own);
    return block;
}

void* own_resize(void* const block, const size_t size) noexcept {
    void* const result = resize_block(block, size, default_alignment, Source::own);
    return result;
}

void own_release(void* const block) noexcept { release_block(block); }

#endif

}  // namespace stxlib::windows_libc

namespace libc = stxlib::windows_libc;

extern "C" {

#if !defined(STXLIB_LIBC_SANITIZER_ALLOCATOR)

void* __cdecl malloc(const size_t size) {
    void* const block = libc::allocate_block(size, libc::default_alignment, false, libc::Source::caller);
    return block;
}

void* __cdecl calloc(const size_t count, const size_t size) {
    if (size != 0 && count > libc::largest_request / size) {
        libc::set_errno(ENOMEM);
        return nullptr;
    }
    void* const block = libc::allocate_block(count * size, libc::default_alignment, true, libc::Source::caller);
    return block;
}

void* __cdecl realloc(void* const block, const size_t size) {
    void* const result = libc::resize_block(block, size, libc::default_alignment, libc::Source::caller);
    return result;
}

void __cdecl free(void* const block) {
    libc::release_block(block);
}

size_t __cdecl _msize(void* const block) {
    const size_t size = libc::size_of(block);
    return size;
}

#endif  // !STXLIB_LIBC_SANITIZER_ALLOCATOR

void* __cdecl _aligned_malloc(const size_t size, const size_t alignment) {
    if (!libc::is_power_of_two(alignment)) {
        libc::set_errno(EINVAL);
        return nullptr;
    }
    void* const block = libc::allocate_block(size, alignment, false, libc::Source::caller);
    return block;
}

void __cdecl _aligned_free(void* const block) {
    libc::release_block(block);
}

void* __cdecl _aligned_realloc(void* const block, const size_t size, const size_t alignment) {
    if (!libc::is_power_of_two(alignment)) {
        libc::set_errno(EINVAL);
        return nullptr;
    }
    void* const result = libc::resize_block(block, size, alignment, libc::Source::caller);
    return result;
}

size_t __cdecl _aligned_msize(void* const block, const size_t alignment, const size_t offset) {
    static_cast<void>(alignment);
    static_cast<void>(offset);
    const size_t size = libc::size_of(block);
    return size;
}

}  // extern "C"
