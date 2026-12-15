// watchdog_system.cpp: watchdog(4) for the supervisor (watchdog_system.h).
// FreeBSD at releng/15.2: WDIOCPATPAT takes a u_int whose low bits
// (WD_INTERVAL) are the timeout as a power of two of nanoseconds and 0
// (WD_TO_NEVER) stops the watchdog (sys/sys/watchdog.h); the device is
// /dev/fido (sys/dev/watchdog/watchdog.c, make_dev "fido"). A driver that
// cannot take the timeout answers EINVAL.

#include "watchdog_system.h"

#include <cerrno>
#include <cstdint>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/watchdog.h>
#include <unistd.h>

#include "../common/console_line.h"
#include "watchdog_plan.h"

namespace stxwatchdog {

namespace {

static_assert(timeout_power_of_two == WD_TO_16SEC, "the plan's timeout is watchdog(4)'s WD_TO_16SEC");

void report(int console, const char* what, int error_number) noexcept {
    stxruntime::LineText line = stxruntime::empty_line();
    stxruntime::append_text(line, "STXSUPERVISOR watchdog ");
    stxruntime::append_text(line, what);
    if (error_number >= 0) {
        stxruntime::append_text(line, " errno=");
        stxruntime::append_decimal(line, static_cast<std::uint64_t>(static_cast<unsigned int>(error_number)));
    }
    stxruntime::append_text(line, "\n");
    stxruntime::write_line(console, line);
}

[[nodiscard]] int pat_with(int descriptor, unsigned int interval) noexcept {
    u_int argument = interval;
    const int result = ioctl(descriptor, WDIOCPATPAT, &argument);
    return result;
}

}  // namespace

Watchdog::Watchdog() noexcept : descriptor_(-1), armed_(false), pat_failure_reported_(false) {}

bool Watchdog::open(int console) noexcept {
    if (descriptor_ >= 0) {
        return true;
    }
    const int descriptor = ::open("/dev/fido", O_RDWR | O_CLOEXEC);
    if (descriptor < 0) {
        report(console, "absent", errno);
        return false;
    }
    descriptor_ = descriptor;
    return true;
}

bool Watchdog::arm(int console) noexcept {
    if (descriptor_ < 0) {
        return false;
    }
    if (armed_) {
        return true;
    }
    if (pat_with(descriptor_, timeout_power_of_two) != 0) {
        report(console, "refused", errno);
        return false;
    }
    armed_ = true;
    stxruntime::LineText line = stxruntime::empty_line();
    stxruntime::append_text(line, "STXSUPERVISOR watchdog armed timeout_ms=");
    stxruntime::append_decimal(line, timeout_ms);
    stxruntime::append_text(line, "\n");
    stxruntime::write_line(console, line);
    return true;
}

bool Watchdog::armed() const noexcept { return armed_; }

void Watchdog::pat(int console) noexcept {
    if (!armed_) {
        return;
    }
    if (pat_with(descriptor_, timeout_power_of_two) != 0 && !pat_failure_reported_) {
        pat_failure_reported_ = true;
        report(console, "pat-failed", errno);
    }
}

void Watchdog::disarm(int console) noexcept {
    if (!armed_) {
        return;
    }
    (void)pat_with(descriptor_, WD_TO_NEVER);
    armed_ = false;
    report(console, "disarmed", -1);
}

}  // namespace stxwatchdog
