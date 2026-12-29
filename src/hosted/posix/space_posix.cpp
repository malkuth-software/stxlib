// The growable blocks' address space on POSIX hosts under the host
// allocator backend (hosted/space_backend.hpp): mmap with PROT_NONE to
// reserve, mprotect to commit, a fixed anonymous mapping over the range to
// decommit (its pages are dropped, and read zero when committed again),
// munmap to release. Emscripten has no page protection: its mmap is
// zeroed linear memory, mprotect does nothing, and a decommit zeroes.

#include "hosted/space_backend.hpp"

#include <cstring>

#include <sys/mman.h>
#include <unistd.h>

namespace stxlib::host_space {

usize unit() noexcept {
    const long reported = ::sysconf(_SC_PAGESIZE);
    const usize page = reported > 0 ? static_cast<usize>(reported) : 4096;
    const usize result = page > 4096 ? page : 4096;
    return result;
}

void* reserve(const usize bytes) noexcept {
    void* const mapped = ::mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    void* const result = mapped == MAP_FAILED ? nullptr : mapped;
    return result;
}

bool commit(void* const address, const usize bytes) noexcept {
    const bool result = ::mprotect(address, bytes, PROT_READ | PROT_WRITE) == 0;
    return result;
}

void decommit(void* const address, const usize bytes) noexcept {
#if defined(__EMSCRIPTEN__)
    std::memset(address, 0, bytes);
#else
    // Replaced in place by fresh pages with no access: the old ones go back
    // to the host. If the host refuses, the range stays committed and is
    // zeroed instead, so a later commit still reads zero.
    void* const replaced = ::mmap(address, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    if (replaced == MAP_FAILED) std::memset(address, 0, bytes);
#endif
}

void release(void* const address, const usize bytes) noexcept { static_cast<void>(::munmap(address, bytes)); }

} // namespace stxlib::host_space
