// The growable blocks' address space on Windows under the host allocator
// backend (hosted/space_backend.hpp): VirtualAlloc with MEM_RESERVE, then
// MEM_COMMIT; VirtualFree with MEM_DECOMMIT (committed again, the pages
// read zero) and MEM_RELEASE. The commit granularity is the page; the
// reservation's address is the host's allocation granularity (64 KiB),
// which VirtualAlloc chooses.

#if !defined(WIN32_LEAN_AND_MEAN)
#define WIN32_LEAN_AND_MEAN
#endif
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <windows.h>

#include "hosted/space_backend.hpp"

namespace stxlib::host_space {

usize unit() noexcept {
    SYSTEM_INFO info{};
    ::GetSystemInfo(&info);
    const usize page = info.dwPageSize > 0 ? static_cast<usize>(info.dwPageSize) : 4096;
    const usize result = page > 4096 ? page : 4096;
    return result;
}

void* reserve(const usize bytes) noexcept {
    void* const result = ::VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS);
    return result;
}

bool commit(void* const address, const usize bytes) noexcept {
    const bool result = ::VirtualAlloc(address, bytes, MEM_COMMIT, PAGE_READWRITE) != nullptr;
    return result;
}

void decommit(void* const address, const usize bytes) noexcept {
    static_cast<void>(::VirtualFree(address, bytes, MEM_DECOMMIT));
}

void release(void* const address, const usize bytes) noexcept {
    static_cast<void>(bytes);
    static_cast<void>(::VirtualFree(address, 0, MEM_RELEASE));
}

} // namespace stxlib::host_space
