// The heap: malloc, calloc, realloc, free and _msize over the process heap
// (GetProcessHeap, HeapAlloc and the rest), the heap Microsoft's C runtime
// uses too. It is the process's, not the image's, so a block may be
// allocated in one image and freed in another, as with ucrtbase.dll: libc++,
// the C ABI DLL and the program can pass ownership freely.
//
// _aligned_malloc and its family (Learn, "_aligned_malloc"): a block from
// the heap with room for the alignment and a header just below the aligned
// address holding the heap block and the requested size; only
// _aligned_free and _aligned_realloc may release such a block, as Learn
// requires.
//
// Failure sets errno to ENOMEM and returns null (C17 7.22.3; Learn). A
// request for zero bytes returns a unique block. realloc of a block to zero
// bytes frees it and returns null, as Microsoft's realloc does.

#include "libc_internal.hpp"

#include <malloc.h>
#include <string.h>

namespace stxlib::windows_libc {

namespace {

// Requests above this fail before reaching the heap (Learn, "_HEAP_MAXREQ").
constexpr size_t largest_request = static_cast<size_t>(-1) - 0x1F;

struct AlignedHeader final {
    void* block;
    size_t size;
};

HANDLE process_heap() noexcept {
    HANDLE const heap = GetProcessHeap();
    return heap;
}

bool is_power_of_two(const size_t value) noexcept {
    const bool result = value != 0 && (value & (value - 1)) == 0;
    return result;
}

AlignedHeader* header_of(void* const block) noexcept {
    const uintptr_t address = reinterpret_cast<uintptr_t>(block);
    AlignedHeader* const header = reinterpret_cast<AlignedHeader*>(address - sizeof(AlignedHeader));
    return header;
}

void* aligned_allocate(const size_t size, size_t alignment) noexcept {
    if (!is_power_of_two(alignment)) {
        set_errno(EINVAL);
        return nullptr;
    }
    if (alignment < alignof(AlignedHeader)) alignment = alignof(AlignedHeader);
    const size_t overhead = alignment - 1 + sizeof(AlignedHeader);
    if (size > largest_request - overhead) {
        set_errno(ENOMEM);
        return nullptr;
    }
    void* const block = HeapAlloc(process_heap(), 0, size + overhead);
    if (block == nullptr) {
        set_errno(ENOMEM);
        return nullptr;
    }
    const uintptr_t first = reinterpret_cast<uintptr_t>(block) + sizeof(AlignedHeader);
    const uintptr_t aligned = (first + (alignment - 1)) & ~static_cast<uintptr_t>(alignment - 1);
    void* const result = reinterpret_cast<void*>(aligned);
    AlignedHeader* const header = header_of(result);
    (*header).block = block;
    (*header).size = size;
    return result;
}

}  // namespace

}  // namespace stxlib::windows_libc

using stxlib::windows_libc::AlignedHeader;
using stxlib::windows_libc::header_of;
using stxlib::windows_libc::largest_request;
using stxlib::windows_libc::process_heap;
using stxlib::windows_libc::set_errno;

extern "C" {

void* __cdecl malloc(const size_t size) {
    if (size > largest_request) {
        set_errno(ENOMEM);
        return nullptr;
    }
    void* const block = HeapAlloc(process_heap(), 0, size == 0 ? 1 : size);
    if (block == nullptr) set_errno(ENOMEM);
    return block;
}

void* __cdecl calloc(const size_t count, const size_t size) {
    if (size != 0 && count > largest_request / size) {
        set_errno(ENOMEM);
        return nullptr;
    }
    const size_t total = count * size;
    void* const block = HeapAlloc(process_heap(), HEAP_ZERO_MEMORY, total == 0 ? 1 : total);
    if (block == nullptr) set_errno(ENOMEM);
    return block;
}

void* __cdecl realloc(void* const block, const size_t size) {
    if (block == nullptr) {
        void* const fresh = malloc(size);
        return fresh;
    }
    if (size == 0) {
        free(block);
        return nullptr;
    }
    if (size > largest_request) {
        set_errno(ENOMEM);
        return nullptr;
    }
    void* const moved = HeapReAlloc(process_heap(), 0, block, size);
    if (moved == nullptr) set_errno(ENOMEM);
    return moved;
}

void __cdecl free(void* const block) {
    if (block != nullptr) static_cast<void>(HeapFree(process_heap(), 0, block));
}

size_t __cdecl _msize(void* const block) {
    if (block == nullptr) stxlib::windows_libc::invalid_parameter();
    const size_t size = HeapSize(process_heap(), 0, block);
    return size;
}

void* __cdecl _aligned_malloc(const size_t size, const size_t alignment) {
    void* const block = stxlib::windows_libc::aligned_allocate(size, alignment);
    return block;
}

void __cdecl _aligned_free(void* const block) {
    if (block == nullptr) return;
    const AlignedHeader* const header = header_of(block);
    static_cast<void>(HeapFree(process_heap(), 0, (*header).block));
}

void* __cdecl _aligned_realloc(void* const block, const size_t size, const size_t alignment) {
    if (block == nullptr) {
        void* const fresh = _aligned_malloc(size, alignment);
        return fresh;
    }
    if (size == 0) {
        _aligned_free(block);
        return nullptr;
    }
    void* const moved = _aligned_malloc(size, alignment);
    if (moved == nullptr) return nullptr;
    const AlignedHeader* const header = header_of(block);
    const size_t kept = (*header).size < size ? (*header).size : size;
    memcpy(moved, block, kept);
    _aligned_free(block);
    return moved;
}

size_t __cdecl _aligned_msize(void* const block, const size_t alignment, const size_t offset) {
    static_cast<void>(alignment);
    static_cast<void>(offset);
    if (block == nullptr) stxlib::windows_libc::invalid_parameter();
    const AlignedHeader* const header = header_of(block);
    return (*header).size;
}

}  // extern "C"
