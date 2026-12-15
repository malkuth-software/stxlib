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
// The header is sealed: the backend block's address (16-aligned, below
// 2^48) and the size (below 2^48) share their two words with a 36-bit tag,
// a keyed hash of the block's address, the backend block and the size. The
// key is drawn once per image from the time, the process and the
// addresses in it. Before any read of a size, any copy and any write,
// free, realloc and _msize open the header: the tag must match, the
// backend block must lie below the block by at least the header, and the
// backend must own it (heap/heap.hpp, owns). A pointer that fails is an
// invalid parameter: the process ends by __fastfail. So a stray write
// below a block, a pointer into a block, a block freed already or another
// image's block ends the process before its memory is touched. The key is
// no secret from code that can read this image's memory: the seal stops
// mistakes and blind forgery, not an attacker who reads the heap. Opening
// the header reads the 16 bytes below the pointer; a pointer whose 16 bytes
// below are not mapped faults there.
//
// The heap is this image's (as the C library's other state): a block is
// released by the image that allocated it, the rule Microsoft documents for
// separate copies of its static runtime (Learn, "Potential errors passing
// CRT objects across DLL boundaries"). What another image's block does
// depends on the backend (README.md, "Heap").
//
// Failure sets errno to ENOMEM and returns null (C17 7.22.3; Learn). A
// request for zero bytes returns a unique block. realloc of a block to zero
// bytes frees it and returns null, as Microsoft's realloc does; realloc to
// a smaller size keeps the block. A request at or above 2^48 bytes fails.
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

// The sealed header (above): base_word holds the backend block's address
// shifted right by 4 in its low 44 bits and 20 tag bits above; size_word
// holds the size in its low 48 bits and 16 tag bits above.
struct BlockHeader final {
    uint64_t base_word;
    uint64_t size_word;
};
static_assert(sizeof(BlockHeader) == 16, "the header keeps 16-byte alignment on both 64-bit targets");
static_assert(sizeof(void*) == 8, "the sealed header packs 64-bit addresses");

constexpr size_t header_bytes = sizeof(BlockHeader);
// malloc's alignment, and the backend's (heap/heap.hpp).
constexpr size_t default_alignment = 16;
// Requests above this fail before reaching the heap (Learn, "_HEAP_MAXREQ").
constexpr size_t largest_request = static_cast<size_t>(-1) - 0x1F;
// The sizes and addresses the header holds: below 2^48.
constexpr uint64_t field_limit = static_cast<uint64_t>(1) << 48;
constexpr uint64_t low_44 = (static_cast<uint64_t>(1) << 44) - 1;
constexpr uint64_t low_48 = field_limit - 1;

// SplitMix64's finaliser: every input bit reaches every output bit.
uint64_t mix(uint64_t value) noexcept {
    value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9u;
    value = (value ^ (value >> 27)) * 0x94D049BB133111EBu;
    value = value ^ (value >> 31);
    return value;
}

constinit uint64_t sealing_key = 0;

// The image's key, drawn on first use; never zero once drawn. Two threads
// that draw at once keep the first one stored.
uint64_t key() noexcept {
    const uint64_t known = __atomic_load_n(&sealing_key, __ATOMIC_RELAXED);
    if (known != 0) return known;
    LARGE_INTEGER counter{};
    static_cast<void>(QueryPerformanceCounter(&counter));
    const uint64_t local = reinterpret_cast<uintptr_t>(&counter);
    uint64_t drawn = mix(static_cast<uint64_t>(counter.QuadPart) ^ (local << 7));
    drawn = mix(drawn ^ GetTickCount64() ^ (static_cast<uint64_t>(GetCurrentProcessId()) << 32));
    drawn = mix(drawn ^ reinterpret_cast<uintptr_t>(&sealing_key) ^ GetCurrentThreadId());
    drawn = drawn | 1;
    uint64_t expected = 0;
    if (__atomic_compare_exchange_n(&sealing_key, &expected, drawn, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        return drawn;
    }
    return expected;
}

// The 36-bit tag of a header: block, base and size under the key.
uint64_t tag_of(const uintptr_t block, const uintptr_t base, const uint64_t size) noexcept {
    const uint64_t first = mix(static_cast<uint64_t>(block) ^ key());
    const uint64_t second = mix(first ^ static_cast<uint64_t>(base));
    const uint64_t tag = mix(second ^ size) >> 28;
    return tag;
}

BlockHeader* header_of(const void* const block) noexcept {
    const uintptr_t address = reinterpret_cast<uintptr_t>(block);
    BlockHeader* const header = reinterpret_cast<BlockHeader*>(address - header_bytes);
    return header;
}

void seal(void* const block, void* const base, const size_t size) noexcept {
    const uintptr_t block_address = reinterpret_cast<uintptr_t>(block);
    const uintptr_t base_address = reinterpret_cast<uintptr_t>(base);
    const uint64_t tag = tag_of(block_address, base_address, size);
    BlockHeader& header = *header_of(block);
    header.base_word = (static_cast<uint64_t>(base_address) >> 4) | ((tag >> 16) << 44);
    header.size_word = static_cast<uint64_t>(size) | ((tag & 0xFFFF) << 48);
}

// A block's opened header: its backend block and its size.
struct Opened final {
    void* base;
    size_t size;
};

// Opens block's header or ends the process (the checks above). block is
// not null.
Opened open_header(const void* const block) noexcept {
    const uintptr_t block_address = reinterpret_cast<uintptr_t>(block);
    if ((block_address & (default_alignment - 1)) != 0 || block_address < header_bytes) invalid_parameter();
    const BlockHeader header = *header_of(block);
    const uintptr_t base_address = static_cast<uintptr_t>((header.base_word & low_44) << 4);
    const uint64_t size = header.size_word & low_48;
    const uint64_t tag = ((header.base_word >> 44) << 16) | (header.size_word >> 48);
    if (tag != tag_of(block_address, base_address, size)) invalid_parameter();
    if (base_address == 0 || base_address > block_address - header_bytes) invalid_parameter();
    void* const base = reinterpret_cast<void*>(base_address);
    if (!heap::owns(base)) invalid_parameter();
    const Opened opened{base, static_cast<size_t>(size)};
    return opened;
}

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
    if (size > largest_request - alignment || size + alignment >= field_limit) {
        set_errno(ENOMEM);
        return nullptr;
    }
    void* const base = heap::allocate(size + alignment);
    if (base == nullptr) {
        set_errno(ENOMEM);
        return nullptr;
    }
    if (reinterpret_cast<uintptr_t>(base) >= field_limit) {
        // An address the header cannot hold; neither 64-bit target's user
        // space reaches it.
        static_cast<void>(heap::release(base));
        set_errno(ENOMEM);
        return nullptr;
    }
    const uintptr_t first = reinterpret_cast<uintptr_t>(base) + header_bytes;
    const uintptr_t aligned = (first + (alignment - 1)) & ~static_cast<uintptr_t>(alignment - 1);
    void* const block = reinterpret_cast<void*>(aligned);
    seal(block, base, size);
    if (zeroed && size != 0) memset(block, 0, size);
    return block;
}

void release_block(void* const block) noexcept {
    if (block == nullptr) return;
    const Opened opened = open_header(block);
    if (!heap::release(opened.base)) invalid_parameter();
}

size_t size_of(void* const block) noexcept {
    if (block == nullptr) invalid_parameter();
    const Opened opened = open_header(block);
    return opened.size;
}

// realloc's rule at any alignment: a null block allocates, size zero
// releases, a smaller size keeps the block, a larger one moves it. The
// header is opened before the block is resized, copied or released.
void* resize_block(void* const block, const size_t size, const size_t alignment) noexcept {
    if (block == nullptr) {
        void* const fresh = allocate_block(size, alignment, false);
        return fresh;
    }
    const Opened opened = open_header(block);
    if (size == 0) {
        if (!heap::release(opened.base)) invalid_parameter();
        return nullptr;
    }
    const uintptr_t address = reinterpret_cast<uintptr_t>(block);
    const size_t effective = alignment < default_alignment ? default_alignment : alignment;
    if (size <= opened.size && (address & (effective - 1)) == 0) {
        seal(block, opened.base, size);
        return block;
    }
    void* const moved = allocate_block(size, alignment, false);
    if (moved == nullptr) return nullptr;
    const size_t kept = opened.size < size ? opened.size : size;
    memcpy(moved, block, kept);
    if (!heap::release(opened.base)) invalid_parameter();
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
