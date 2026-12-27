// The replaceable global allocation and deallocation functions
// ([new.delete]) on Emscripten, over the C heap malloc_emscripten.cpp
// supplies from stx_minmallocpp, as src/hosted/windows/msvc_runtime/
// new_delete.cpp does on Windows. Emscripten's libc++ and libc++abi define
// them weakly over malloc (new.cpp, stdlib_new_delete.cpp); these are strong
// and come first in the link, so a web program's operator new is STXlib's
// whichever of the two would have been taken, and a program's own
// replacement, an object file, still takes precedence over these archive
// members ([replacement.functions]).
//
// Storage: malloc and free, and memalign for alignments above the default,
// whose blocks free releases (one allocator). A failed allocation calls the
// new-handler while one is installed and retries ([new.delete.single]p3);
// without one, the throwing forms throw std::bad_alloc and the nothrow
// forms return null.
//
// This file is compiled with exceptions (CMakeLists.txt sets -fexceptions
// on its parts, stxlib_state's other sources having none): the throwing
// forms throw, and the nothrow forms catch std::bad_alloc from a
// new-handler, as the standard requires them to report it as a null result.

// Each function is its own archive member, so a program that replaces some of
// them (a test injecting allocation failures replaces operator new and delete
// but not the nothrow forms) does not also pull in this file's definitions of
// those it replaced: CMakeLists.txt compiles the file once per function with
// STXLIB_NEW_DELETE_PART set to its index. Without it, every function is
// defined.
#ifdef STXLIB_NEW_DELETE_PART
#define STXLIB_NEW_DELETE_IN_PART(index) (STXLIB_NEW_DELETE_PART == (index))
#else
#define STXLIB_NEW_DELETE_IN_PART(index) 1
#endif

#include <malloc.h>
#include <new>
#include <stddef.h>
#include <stdlib.h>

namespace {

// malloc's blocks are aligned to 16 bytes (malloc_emscripten.cpp), which
// covers __STDCPP_DEFAULT_NEW_ALIGNMENT__; larger alignments take memalign.
[[maybe_unused]] constexpr size_t default_alignment = __STDCPP_DEFAULT_NEW_ALIGNMENT__;

[[maybe_unused]] void* allocate_or_null(const size_t size) noexcept {
    const size_t request = size == 0 ? 1 : size;
    return malloc(request);
}

[[maybe_unused]] void* allocate_aligned_or_null(const size_t size, const size_t alignment) noexcept {
    const size_t request = size == 0 ? 1 : size;
    return memalign(alignment, request);
}

[[maybe_unused]] void* allocate(const size_t size) {
    void* block = allocate_or_null(size);
    while (block == nullptr) {
        const std::new_handler handler = std::get_new_handler();
        if (handler == nullptr) throw std::bad_alloc();
        handler();
        block = allocate_or_null(size);
    }
    return block;
}

[[maybe_unused]] void* allocate_aligned(const size_t size, const size_t alignment) {
    void* block = allocate_aligned_or_null(size, alignment);
    while (block == nullptr) {
        const std::new_handler handler = std::get_new_handler();
        if (handler == nullptr) throw std::bad_alloc();
        handler();
        block = allocate_aligned_or_null(size, alignment);
    }
    return block;
}

[[maybe_unused]] void* allocate_nothrow(const size_t size) noexcept {
    void* block = allocate_or_null(size);
    while (block == nullptr) {
        const std::new_handler handler = std::get_new_handler();
        if (handler == nullptr) return nullptr;
        try {
            handler();
        } catch (const std::bad_alloc&) {
            return nullptr;
        }
        block = allocate_or_null(size);
    }
    return block;
}

[[maybe_unused]] void* allocate_aligned_nothrow(const size_t size, const size_t alignment) noexcept {
    void* block = allocate_aligned_or_null(size, alignment);
    while (block == nullptr) {
        const std::new_handler handler = std::get_new_handler();
        if (handler == nullptr) return nullptr;
        try {
            handler();
        } catch (const std::bad_alloc&) {
            return nullptr;
        }
        block = allocate_aligned_or_null(size, alignment);
    }
    return block;
}

[[maybe_unused]] size_t alignment_value(const std::align_val_t alignment) noexcept {
    const size_t value = static_cast<size_t>(alignment);
    return value < default_alignment ? default_alignment : value;
}

} // namespace

#if STXLIB_NEW_DELETE_IN_PART(0)
void* operator new(const size_t size) {
    return allocate(size);
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(1)
void* operator new[](const size_t size) {
    return allocate(size);
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(2)
void* operator new(const size_t size, const std::nothrow_t&) noexcept {
    return allocate_nothrow(size);
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(3)
void* operator new[](const size_t size, const std::nothrow_t&) noexcept {
    return allocate_nothrow(size);
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(4)
void* operator new(const size_t size, const std::align_val_t alignment) {
    return allocate_aligned(size, alignment_value(alignment));
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(5)
void* operator new[](const size_t size, const std::align_val_t alignment) {
    return allocate_aligned(size, alignment_value(alignment));
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(6)
void* operator new(const size_t size, const std::align_val_t alignment, const std::nothrow_t&) noexcept {
    return allocate_aligned_nothrow(size, alignment_value(alignment));
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(7)
void* operator new[](const size_t size, const std::align_val_t alignment, const std::nothrow_t&) noexcept {
    return allocate_aligned_nothrow(size, alignment_value(alignment));
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(8)
void operator delete(void* const block) noexcept {
    free(block);
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(9)
void operator delete[](void* const block) noexcept {
    free(block);
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(10)
void operator delete(void* const block, const size_t size) noexcept {
    static_cast<void>(size);
    free(block);
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(11)
void operator delete[](void* const block, const size_t size) noexcept {
    static_cast<void>(size);
    free(block);
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(12)
void operator delete(void* const block, const std::nothrow_t&) noexcept {
    free(block);
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(13)
void operator delete[](void* const block, const std::nothrow_t&) noexcept {
    free(block);
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(14)
void operator delete(void* const block, const std::align_val_t alignment) noexcept {
    static_cast<void>(alignment);
    free(block);
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(15)
void operator delete[](void* const block, const std::align_val_t alignment) noexcept {
    static_cast<void>(alignment);
    free(block);
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(16)
void operator delete(void* const block, const size_t size, const std::align_val_t alignment) noexcept {
    static_cast<void>(size);
    static_cast<void>(alignment);
    free(block);
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(17)
void operator delete[](void* const block, const size_t size, const std::align_val_t alignment) noexcept {
    static_cast<void>(size);
    static_cast<void>(alignment);
    free(block);
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(18)
void operator delete(void* const block, const std::align_val_t alignment, const std::nothrow_t&) noexcept {
    static_cast<void>(alignment);
    free(block);
}
#endif

#if STXLIB_NEW_DELETE_IN_PART(19)
void operator delete[](void* const block, const std::align_val_t alignment, const std::nothrow_t&) noexcept {
    static_cast<void>(alignment);
    free(block);
}
#endif
