// The heap's C entries: malloc, calloc, realloc, free, _msize and the
// _aligned_malloc family, over the allocator seam (heap/heap.hpp; the
// backend is stx_minmallocpp by default, README.md "Heap").
//
// Every block carries a 16-byte header just below the address the caller
// gets: the backend block it lives in and the size asked for. That gives
// _msize and realloc the size, and lets the aligned family place a block at
// any power-of-two alignment inside a larger backend block. So malloc's and
// _aligned_malloc's blocks are one kind here: each family's release takes
// the other's blocks too (Learn asks callers not to rely on that).
//
// The heap is this image's (as the C library's other state): a block is
// released by the image that allocated it, the rule Microsoft documents for
// separate copies of its static runtime (Learn, "Potential errors passing
// CRT objects across DLL boundaries"). A release the backend refuses (a
// block of another image, or not a block) is an invalid parameter: the
// process ends by __fastfail.
//
// Failure sets errno to ENOMEM and returns null (C17 7.22.3; Learn). A
// request for zero bytes returns a unique block. realloc of a block to zero
// bytes frees it and returns null, as Microsoft's realloc does; realloc to
// a smaller size keeps the block.
//
// In an AddressSanitizer build (STXLIB_LIBC_SANITIZER_ALLOCATOR) the five
// plain entries are compiler-rt's and are not defined here; the aligned
// family stays, over the sanitizer's malloc (heap/sanitizer.cpp).

#include "libc_internal.hpp"

#include "heap/heap.hpp"

#include <malloc.h>
#include <string.h>

namespace stxlib::windows_libc {

namespace {

struct BlockHeader final {
    void* base;
    size_t size;
};
static_assert(sizeof(BlockHeader) == 16, "the header keeps 16-byte alignment on both 64-bit targets");

constexpr size_t header_bytes = sizeof(BlockHeader);
// malloc's alignment, and the backend's (heap/heap.hpp).
constexpr size_t default_alignment = 16;
// Requests above this fail before reaching the heap (Learn, "_HEAP_MAXREQ").
constexpr size_t largest_request = static_cast<size_t>(-1) - 0x1F;

bool is_power_of_two(const size_t value) noexcept {
    const bool result = value != 0 && (value & (value - 1)) == 0;
    return result;
}

BlockHeader* header_of(void* const block) noexcept {
    const uintptr_t address = reinterpret_cast<uintptr_t>(block);
    BlockHeader* const header = reinterpret_cast<BlockHeader*>(address - header_bytes);
    return header;
}

// `size` bytes at `alignment` (a power of two), zeroed when asked. The
// backend block is 16-aligned, so the header's 16 bytes plus at most
// alignment - 16 bytes of padding fit in `alignment` extra bytes.
void* allocate_block(const size_t size, const size_t requested_alignment, const bool zeroed) noexcept {
    const size_t alignment = requested_alignment < default_alignment ? default_alignment : requested_alignment;
    if (size > largest_request - alignment) {
        set_errno(ENOMEM);
        return nullptr;
    }
    void* const base = heap::allocate(size + alignment);
    if (base == nullptr) {
        set_errno(ENOMEM);
        return nullptr;
    }
    const uintptr_t first = reinterpret_cast<uintptr_t>(base) + header_bytes;
    const uintptr_t aligned = (first + (alignment - 1)) & ~static_cast<uintptr_t>(alignment - 1);
    void* const block = reinterpret_cast<void*>(aligned);
    BlockHeader* const header = header_of(block);
    (*header).base = base;
    (*header).size = size;
    if (zeroed && size != 0) memset(block, 0, size);
    return block;
}

void release_block(void* const block) noexcept {
    if (block == nullptr) return;
    void* const base = (*header_of(block)).base;
    if (!heap::release(base)) invalid_parameter();
}

size_t size_of(void* const block) noexcept {
    if (block == nullptr) invalid_parameter();
    const size_t size = (*header_of(block)).size;
    return size;
}

// realloc's rule at any alignment: a null block allocates, size zero
// releases, a smaller size keeps the block, a larger one moves it.
void* resize_block(void* const block, const size_t size, const size_t alignment) noexcept {
    if (block == nullptr) {
        void* const fresh = allocate_block(size, alignment, false);
        return fresh;
    }
    if (size == 0) {
        release_block(block);
        return nullptr;
    }
    BlockHeader* const header = header_of(block);
    const uintptr_t address = reinterpret_cast<uintptr_t>(block);
    const size_t effective = alignment < default_alignment ? default_alignment : alignment;
    if (size <= (*header).size && (address & (effective - 1)) == 0) {
        (*header).size = size;
        return block;
    }
    void* const moved = allocate_block(size, alignment, false);
    if (moved == nullptr) return nullptr;
    const size_t kept = (*header).size < size ? (*header).size : size;
    memcpy(moved, block, kept);
    release_block(block);
    return moved;
}

}  // namespace

}  // namespace stxlib::windows_libc

namespace libc = stxlib::windows_libc;

extern "C" {

#if !defined(STXLIB_LIBC_SANITIZER_ALLOCATOR)

void* __cdecl malloc(const size_t size) {
    void* const block = libc::allocate_block(size, libc::default_alignment, false);
    return block;
}

void* __cdecl calloc(const size_t count, const size_t size) {
    if (size != 0 && count > libc::largest_request / size) {
        libc::set_errno(ENOMEM);
        return nullptr;
    }
    void* const block = libc::allocate_block(count * size, libc::default_alignment, true);
    return block;
}

void* __cdecl realloc(void* const block, const size_t size) {
    void* const result = libc::resize_block(block, size, libc::default_alignment);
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
    void* const block = libc::allocate_block(size, alignment, false);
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
    void* const result = libc::resize_block(block, size, alignment);
    return result;
}

size_t __cdecl _aligned_msize(void* const block, const size_t alignment, const size_t offset) {
    static_cast<void>(alignment);
    static_cast<void>(offset);
    const size_t size = libc::size_of(block);
    return size;
}

}  // extern "C"
