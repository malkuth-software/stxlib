// watchdog_plan.h: the hardware watchdog's timing (the test host's remote
// reset, appliance/C2_DESIGN.md, "Remote operation"; the owner's rule,
// 2026-12-15: a hung system resets itself).
//
// The supervisor arms the kernel's watchdog (watchdog(4), /dev/fido; the
// Pi 4's is bcm2835_wdog, files.arm64 under SOC_BRCM_BCM2838, which the
// BCM2711 device tree's "brcm,bcm2835-pm-wdt" matches) with
// timeout_ms and pats it once per turn of its main loop. The loop never
// waits longer than pat_interval_ms while the watchdog is armed
// (bounded_wait_ms), so a supervisor that stops turning its loop (a hang in
// the kernel, a deadlock, a livelock in the supervisor) stops the pats, and
// the hardware resets the unit timeout_ms later. The boot that follows is a
// boot like any other: the A/B slot rule and the failsafe path apply.
//
// The watchdog is disarmed only on the supervisor's own power-off (the Pi
// 4 halts rather than cutting power, and an armed watchdog would start it
// again); a reboot leaves it armed, so a reboot that hangs still resets.
//
// Pure code: constants and one function.

#ifndef STXLIB_RUNTIME_SUPERVISOR_WATCHDOG_PLAN_H
#define STXLIB_RUNTIME_SUPERVISOR_WATCHDOG_PLAN_H

#include <cstdint>

namespace stxwatchdog {

// watchdog(4) takes the timeout as a power of two of nanoseconds in the
// low bits of its argument (sys/sys/watchdog.h, WD_TO_8SEC = 33): 2^33 ns
// is about 8.6 s. The Pi 4's driver arms only 1 to 15 whole seconds
// (bcm2835_wdog.c at the pin: 2^34 ns, WD_TO_16SEC, is 17 s and refused
// with EINVAL), so 8 s is the largest power of two every board takes.
constexpr unsigned int timeout_power_of_two = 33u;
constexpr std::uint64_t timeout_ms = (std::uint64_t{1} << timeout_power_of_two) / 1000000u;
// A pat at least this often: three missed pats still leave a margin.
constexpr std::uint64_t pat_interval_ms = 2000u;

// The loop's wait, shortened to the pat interval while armed.
[[nodiscard]] constexpr std::uint64_t bounded_wait_ms(std::uint64_t wait_ms, bool armed) noexcept {
    return armed && wait_ms > pat_interval_ms ? pat_interval_ms : wait_ms;
}

}  // namespace stxwatchdog

#endif  // STXLIB_RUNTIME_SUPERVISOR_WATCHDOG_PLAN_H
