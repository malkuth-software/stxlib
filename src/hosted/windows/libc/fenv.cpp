// The floating-point environment (C17 7.6) over llvm-libc's register access
// (src/__support/FPUtil/FEnvImpl.h: MXCSR on x86_64, FPCR and FPSR on
// aarch64). fenv_t holds the control and status words (8 bytes, as
// Microsoft's); FE_DFL_ENV is &_Fenv1, the start-up state: round to nearest,
// every exception masked and clear.
//
// This file must not include libc/shared: that makes FEnvImpl.h call these
// very functions (LIBC_MATH_USE_SYSTEM_FENV).

#include "libc_internal.hpp"

#include "src/__support/FPUtil/FEnvImpl.h"

#include <fenv.h>

#ifdef LIBC_MATH_USE_SYSTEM_FENV
#error "fenv.cpp is the system fenv: build it without LIBC_MATH_USE_SYSTEM_FENV"
#endif

namespace fputil = LIBC_NAMESPACE::fputil;

extern "C" {

// The start-up state as get_env writes it. x86_64: MXCSR twice (llvm-libc
// keeps the control and status halves of one register in the two words),
// 0x1F80 being round to nearest with every exception masked and clear.
// aarch64: FPCR and FPSR, both zero (no trap enabled, no flag set). A copy
// of _Fenv1 passed to fesetenv sets that state, as FE_DFL_ENV itself does.
#if defined(__x86_64__)
const fenv_t _Fenv1 = {{0x1F80, 0x1F80}};
#else
const fenv_t _Fenv1 = {{0, 0}};
#endif

int __cdecl feclearexcept(const int exceptions) {
    return fputil::clear_except(exceptions & FE_ALL_EXCEPT);
}

int __cdecl fetestexcept(const int exceptions) {
    return fputil::test_except(exceptions & FE_ALL_EXCEPT);
}

int __cdecl fegetexceptflag(fexcept_t* const flags, const int exceptions) {
    if (flags == nullptr) return 1;
    *flags = static_cast<fexcept_t>(fputil::test_except(FE_ALL_EXCEPT) & exceptions & FE_ALL_EXCEPT);
    return 0;
}

int __cdecl fesetexceptflag(const fexcept_t* const flags, const int exceptions) {
    if (flags == nullptr) return 1;
    const int chosen = exceptions & FE_ALL_EXCEPT;
    static_cast<void>(fputil::clear_except(chosen));
    const int result = fputil::set_except(static_cast<int>(*flags) & chosen);
    return result;
}

int __cdecl feraiseexcept(const int exceptions) {
    return fputil::raise_except(exceptions & FE_ALL_EXCEPT);
}

int __cdecl fegetround(void) {
    return fputil::get_round();
}

int __cdecl fesetround(const int mode) {
    if (mode != FE_TONEAREST && mode != FE_DOWNWARD && mode != FE_UPWARD && mode != FE_TOWARDZERO) return 1;
    return fputil::set_round(mode);
}

int __cdecl fegetenv(fenv_t* const environment) {
    if (environment == nullptr) return 1;
    return fputil::get_env(environment);
}

int __cdecl fesetenv(const fenv_t* const environment) {
    if (environment == nullptr) return 1;
    return fputil::set_env(environment);
}

int __cdecl feholdexcept(fenv_t* const environment) {
    if (environment == nullptr || fputil::get_env(environment) != 0) return 1;
    static_cast<void>(fputil::clear_except(FE_ALL_EXCEPT));
    static_cast<void>(fputil::disable_except(FE_ALL_EXCEPT));
    return 0;
}

int __cdecl feupdateenv(const fenv_t* const environment) {
    if (environment == nullptr) return 1;
    const int raised = fputil::test_except(FE_ALL_EXCEPT);
    if (fputil::set_env(environment) != 0) return 1;
    const int result = fputil::raise_except(raised);
    return result;
}

}  // extern "C"
