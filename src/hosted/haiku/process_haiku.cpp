// The process module on Haiku (hosted/process_backend.hpp). Facts from
// Haiku R1/beta6's public headers (os/kernel/OS.h) and libroot's exports:
//   - Arguments: libroot keeps the program's argument vector in
//     __libc_argc and __libc_argv, which its start-up code sets before any
//     constructor runs (exported data symbols of libroot.so; not in a
//     public header). get_team_info's args field holds only the first
//     64 bytes of the command line, so it is not used.
//   - The initial thread: a team's main thread has the team's id
//     (find_thread(NULL) returns the calling thread's id, getpid the
//     team's).
//   - Memory: the resident set is the sum of ram_size over the team's
//     areas (get_next_area_info). Haiku keeps no peak; the peak reported is
//     the larger of this reading and the last one this module made.

#include "hosted/process_backend.hpp"

#include "core/host_failure.hpp"
#include "state/state.hpp"

#include <atomic>
#include <cstring>

#include <OS.h>
#include <unistd.h>

extern "C" {
extern int __libc_argc;
extern char** __libc_argv;
}

namespace stxlib::process_backend {

OperationStatus arguments(const usize limit, Growable<char>& raw) noexcept {
    const Operation operation = "stxlib.process.arguments";
    raw.clear();
    if (__libc_argv == nullptr || __libc_argc < 0) return OperationStatus::success();
    usize total = 0;
    for (int index = 0; index < __libc_argc; ++index) {
        const char* const argument = __libc_argv[index];
        if (argument == nullptr) break;
        total += std::strlen(argument) + 1;
    }
    if (total > limit) return host_failure::failed(ErrorKind::limit_exceeded, operation, HostCode::too_long);
    if (!raw.resize(total)) return host_failure::failed(ErrorKind::out_of_memory, operation, HostCode::none);
    usize at = 0;
    for (int index = 0; index < __libc_argc; ++index) {
        const char* const argument = __libc_argv[index];
        if (argument == nullptr) break;
        const usize length = std::strlen(argument) + 1;
        std::memcpy(raw.data() + at, argument, length);
        at += length;
    }
    return OperationStatus::success();
}

u64 process_id() noexcept {
    const u64 result = static_cast<u64>(::getpid());
    return result;
}

OperationStatus is_main_thread(bool& initial) noexcept {
    initial = ::find_thread(nullptr) == static_cast<thread_id>(::getpid());
    return OperationStatus::success();
}

OperationStatus memory(ProcessMemory& report) noexcept {
    report = ProcessMemory{};
    ssize_t cookie = 0;
    area_info area{};
    u64 resident = 0;
    while (::get_next_area_info(B_CURRENT_TEAM, &cookie, &area) == B_OK) {
        resident += static_cast<u64>(area.ram_size);
    }
    report.resident_bytes = resident;
    // Read and written by whichever thread asks; a lost update only lowers
    // the reported peak to a reading that was itself true.
    std::atomic<u64>& peak_seen = state::current_process().peak_resident_seen;
    const u64 previous = peak_seen.load(std::memory_order_relaxed);
    const u64 peak = resident > previous ? resident : previous;
    peak_seen.store(peak, std::memory_order_relaxed);
    report.peak_resident_bytes = peak;
    return OperationStatus::success();
}

} // namespace stxlib::process_backend
