// raise_audio_thread_priority (audio/backend.hpp) on the POSIX hosts.
//
// Host facts (as published, unconfirmed at a pin):
//   - macOS: a Mach time-constraint policy (thread_policy_set with
//     THREAD_TIME_CONSTRAINT_POLICY; period, computation and constraint in
//     Mach absolute-time units from mach_timebase_info) is what the HAL
//     gives its own I/O threads, and any process may ask it for its own;
//   - Linux and FreeBSD: SCHED_FIFO needs CAP_SYS_NICE or an RLIMIT_RTPRIO
//     above 0 (Linux), or root (FreeBSD); without them the call fails with
//     EPERM and the thread stays where it was, which is fine.
// The calling thread is always a STXlib Thread (a backend's device
// thread); this changes its class, not who made it.

#include "audio/backend.hpp"

#include <pthread.h>
#include <sched.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#endif

namespace stxlib::audio::detail {

void raise_audio_thread_priority(const Duration period) noexcept {
#if defined(__APPLE__)
    mach_timebase_info_data_t timebase{};
    if (mach_timebase_info(&timebase) != KERN_SUCCESS || timebase.numer == 0) return;
    const i64 period_ns = period.count_nanoseconds() > 0 ? period.count_nanoseconds() : 10000000;
    const u64 units = static_cast<u64>(period_ns) * timebase.denom / timebase.numer;
    thread_time_constraint_policy_data_t policy{};
    policy.period = static_cast<uint32_t>(units);
    // Half the period to compute, all of it as the deadline.
    policy.computation = static_cast<uint32_t>(units / 2U);
    policy.constraint = static_cast<uint32_t>(units);
    policy.preemptible = 1;
    // mach_thread_self adds a send right, which goes back after the call.
    const thread_port_t self = mach_thread_self();
    static_cast<void>(thread_policy_set(self, THREAD_TIME_CONSTRAINT_POLICY, reinterpret_cast<thread_policy_t>(&policy),
                                        THREAD_TIME_CONSTRAINT_POLICY_COUNT));
    static_cast<void>(mach_port_deallocate(mach_task_self(), self));
#else
    static_cast<void>(period);
    sched_param parameter{};
    const int low = sched_get_priority_min(SCHED_FIFO);
    if (low < 0) return;
    // Low in the real-time range: above every normal thread, below the
    // kernel's and the sound server's own.
    parameter.sched_priority = low + 9;
    static_cast<void>(pthread_setschedparam(pthread_self(), SCHED_FIFO, &parameter));
#endif
}

} // namespace stxlib::audio::detail
