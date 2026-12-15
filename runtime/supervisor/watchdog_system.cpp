// watchdog_system.cpp: watchdog(4) for the supervisor (watchdog_system.h).
// FreeBSD at releng/15.2: WDIOC_SETTIMEOUT takes the timeout as an
// sbintime_t and arms or pats the watchdog; WDIOC_CONTROL with
// WD_CTRL_DISABLE stops it (sys/sys/watchdog.h, as usr.sbin/watchdogd does).
// The power-of-two WDIOCPATPAT is only in COMPAT_FREEBSD14 kernels. The
// device is /dev/fido (sys/dev/watchdog/watchdog.c, make_dev "fido"). A
// driver that cannot take the timeout answers EINVAL.

#include "watchdog_system.h"

#include <cerrno>
#include <cstdint>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/watchdog.h>
#include <unistd.h>

#include "../common/console_line.h"
#include "watchdog_plan.h"

namespace stxwatchdog {

namespace {

static_assert(timeout_power_of_two == WD_TO_8SEC, "the plan's timeout is watchdog(4)'s WD_TO_8SEC");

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

// 2^power nanoseconds as an sbintime_t (32.32 fixed-point seconds), as the
// kernel's own conversion of a WD_INTERVAL value (nstosbt(1ULL << power)).
constexpr sbintime_t sbintime_of_power_of_two(unsigned int power) noexcept {
    const std::uint64_t nanoseconds = std::uint64_t{1} << power;
    const std::uint64_t seconds = nanoseconds / 1000000000u;
    const std::uint64_t remainder = nanoseconds % 1000000000u;
    return static_cast<sbintime_t>((seconds << 32) + (remainder << 32) / 1000000000u);
}

[[nodiscard]] int pat_with(int descriptor) noexcept {
    sbintime_t argument = sbintime_of_power_of_two(timeout_power_of_two);
    const int result = ioctl(descriptor, WDIOC_SETTIMEOUT, &argument);
    return result;
}

[[nodiscard]] int stop(int descriptor) noexcept {
    int control = WD_CTRL_DISABLE;
    const int result = ioctl(descriptor, WDIOC_CONTROL, &control);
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
    if (pat_with(descriptor_) != 0) {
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
    if (pat_with(descriptor_) != 0 && !pat_failure_reported_) {
        pat_failure_reported_ = true;
        report(console, "pat-failed", errno);
    }
}

void Watchdog::disarm(int console) noexcept {
    if (!armed_) {
        return;
    }
    (void)stop(descriptor_);
    armed_ = false;
    report(console, "disarmed", -1);
}

}  // namespace stxwatchdog
