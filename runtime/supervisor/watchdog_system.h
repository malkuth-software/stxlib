// watchdog_system.h: the kernel's watchdog for the supervisor
// (watchdog_plan.h says when; this file does it).
//
// System calls: open, ioctl (WDIOC_SETTIMEOUT, WDIOC_CONTROL), close. The device is opened
// once, before the device ruleset hides every node the base list does not
// name (device_rules.h): the open descriptor stays valid, and no other
// process can reach the device.
//
// Console lines:
//   STXSUPERVISOR watchdog armed timeout_ms=<n> | watchdog absent errno=<n> | watchdog refused errno=<n>
//   STXSUPERVISOR watchdog disarmed

#ifndef STXLIB_RUNTIME_SUPERVISOR_WATCHDOG_SYSTEM_H
#define STXLIB_RUNTIME_SUPERVISOR_WATCHDOG_SYSTEM_H

namespace stxwatchdog {

class Watchdog {
public:
    Watchdog() noexcept;
    Watchdog(const Watchdog&) = delete;
    Watchdog& operator=(const Watchdog&) = delete;

    // Opens /dev/fido (before the device ruleset hides it), unarmed;
    // reports absence on console. False when there is no device.
    bool open(int console) noexcept;
    // Arms the opened device; reports on console. False (and the watchdog
    // unarmed) when it was not opened or refuses the timeout.
    bool arm(int console) noexcept;
    [[nodiscard]] bool armed() const noexcept;
    // One pat; nothing when unarmed. A refused pat is reported once and
    // leaves the watchdog to fire.
    void pat(int console) noexcept;
    // Stops the watchdog (power-off only); reports on console.
    void disarm(int console) noexcept;

private:
    int descriptor_;
    bool armed_;
    bool pat_failure_reported_;
};

}  // namespace stxwatchdog

#endif  // STXLIB_RUNTIME_SUPERVISOR_WATCHDOG_SYSTEM_H
