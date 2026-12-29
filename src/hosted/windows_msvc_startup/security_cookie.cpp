// The stack-protector cookie (clang's -fstack-protector on the MSVC
// target, the counterpart of /GS).
//
// Clang stores __security_cookie, combined with the frame address, in each
// protected frame and calls __security_check_cookie with the combined
// value on the way out. Learn "__security_init_cookie" (2016-11-04): the
// cookie must be set before any protected function runs, and an image that
// supplies its own entry point calls __security_init_cookie itself; every
// entry point here calls it first, so this file and the entry points are
// built without the stack protector.
//
// The initial value is the conventional one the loader recognizes as not
// yet chosen (0x00002B992DDFA232; unconfirmed against a Microsoft page:
// the load configuration's SecurityCookie field points the loader at this
// variable, and Windows replaces the default with a random value at load).
// __security_init_cookie keeps a value the loader has already chosen and
// otherwise draws one from the system's random source (BCryptGenRandom with
// the system-preferred generator, the source STXlib's fill_entropy uses;
// bcrypt.dll is an import of the image, loaded before its entry point
// runs, so nothing is loaded under the loader lock). Nothing the program
// or another process can know or guess goes into it: no time, counter,
// process or thread identity, or address. When the source refuses, the
// process ends at once (__fastfail, FAST_FAIL_FATAL_APP_EXIT): a program
// never runs with a cookie that was not drawn. The top 16 bits are kept
// clear, as the conventional value's are, so that a cookie never looks
// like a canonical address (a hardening convention, not a requirement); a
// draw that lands on the conventional value or 0 is drawn again.
//
// A mismatch ends the process at once with __fastfail
// (FAST_FAIL_STACK_COOKIE_CHECK_FAILURE, winnt.h; Learn "__fastfail"):
// no handler, no unwinding, a Windows Error Reporting record with
// STATUS_STACK_BUFFER_OVERRUN.

#include "hosted/windows_msvc_startup/startup.hpp"

#include <stdint.h>

#include <bcrypt.h>

namespace {

constexpr uint64_t default_security_cookie = 0x00002B992DDFA232ULL;
constexpr uint64_t security_cookie_mask = 0x0000FFFFFFFFFFFFULL;

// A cookie from the system's random source, masked, never the conventional
// value or 0; the process ends when the source refuses.
__attribute__((no_stack_protector)) uint64_t drawn_cookie() noexcept {
    constexpr int attempts = 4;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        uint64_t drawn = 0;
        const NTSTATUS status = BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&drawn), sizeof drawn,
                                                BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        if (status < 0) break;
        const uint64_t cookie = drawn & security_cookie_mask;
        if (cookie != default_security_cookie && cookie != 0) return cookie;
    }
    __fastfail(FAST_FAIL_FATAL_APP_EXIT);
}

}  // namespace

extern "C" {

constinit uintptr_t __security_cookie = default_security_cookie;
constinit uintptr_t __security_cookie_complement = ~default_security_cookie;

__attribute__((no_stack_protector)) void __cdecl __security_init_cookie(void) {
    if (__security_cookie != default_security_cookie) {
        __security_cookie_complement = ~__security_cookie;
        return;
    }
    const uint64_t cookie = drawn_cookie();
    __security_cookie = cookie;
    __security_cookie_complement = ~cookie;
}

__attribute__((noreturn, no_stack_protector)) void __cdecl __report_gsfailure(uintptr_t cookie) {
    static_cast<void>(cookie);
    __fastfail(FAST_FAIL_STACK_COOKIE_CHECK_FAILURE);
}

__attribute__((no_stack_protector)) void __cdecl __security_check_cookie(uintptr_t cookie) {
    if (cookie != __security_cookie) {
        __report_gsfailure(cookie);
    }
}

}  // extern "C"
