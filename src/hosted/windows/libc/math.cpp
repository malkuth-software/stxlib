// The C17 7.12 functions in double and float (long double is double here:
// crt/include/stxlib_math_windows.h forms its long double functions inline
// over these), from llvm-libc's header-only math (libc/shared/math), and the
// Microsoft names the headers declare.
//
// llvm-libc has no double sinh, cosh, tanh, asinh, acosh or atanh; those are
// written here in fdlibm's way over llvm-libc's exp, expm1, log, log1p and
// sqrt. Nor has it a double erf or erfc: those are below (erf_double).
// Errors follow math_errhandling (MATH_ERRNO | MATH_ERREXCEPT): errno EDOM
// or ERANGE and the matching floating-point exception.
//
// Accuracy against Microsoft's runtime: the llvm-libc float functions and
// most double ones are correctly rounded in round-to-nearest (where
// Microsoft's are within an ulp, results change in the last bit); the six
// double hyperbolic functions here are within about 2 ulp, erf within 0.8
// and erfc within 2.6 (erfcf one float ulp); exact operations
// (fabs, floor, fmod, frexp and the like) do not change.
//
// This file includes libc/shared, which makes llvm-libc's math raise its
// exceptions through fenv.h's functions; those are fenv.cpp, built without it.

#include "libc_internal.hpp"

#include "shared/math/acos.h"
#include "shared/math/acosf.h"
#include "shared/math/acoshf.h"
#include "shared/math/asin.h"
#include "shared/math/asinf.h"
#include "shared/math/asinhf.h"
#include "shared/math/atan.h"
#include "shared/math/atan2.h"
#include "shared/math/atan2f.h"
#include "shared/math/atanf.h"
#include "shared/math/atanhf.h"
#include "shared/math/cbrt.h"
#include "shared/math/cbrtf.h"
#include "shared/math/ceil.h"
#include "shared/math/ceilf.h"
#include "shared/math/copysign.h"
#include "shared/math/copysignf.h"
#include "shared/math/cos.h"
#include "shared/math/cosf.h"
#include "shared/math/coshf.h"
#include "shared/math/erff.h"
#include "shared/math/exp.h"
#include "shared/math/exp2.h"
#include "shared/math/exp2f.h"
#include "shared/math/expf.h"
#include "shared/math/expm1.h"
#include "shared/math/expm1f.h"
#include "shared/math/fabs.h"
#include "shared/math/fabsf.h"
#include "shared/math/fdim.h"
#include "shared/math/fdimf.h"
#include "shared/math/floor.h"
#include "shared/math/floorf.h"
#include "shared/math/fma.h"
#include "shared/math/fmaf.h"
#include "shared/math/fmax.h"
#include "shared/math/fmaxf.h"
#include "shared/math/fmin.h"
#include "shared/math/fminf.h"
#include "shared/math/fmod.h"
#include "shared/math/fmodf.h"
#include "shared/math/frexp.h"
#include "shared/math/frexpf.h"
#include "shared/math/hypot.h"
#include "shared/math/hypotf.h"
#include "shared/math/ilogb.h"
#include "shared/math/ilogbf.h"
#include "shared/math/ldexp.h"
#include "shared/math/ldexpf.h"
#include "shared/math/llrint.h"
#include "shared/math/llrintf.h"
#include "shared/math/llround.h"
#include "shared/math/llroundf.h"
#include "shared/math/log.h"
#include "shared/math/log10.h"
#include "shared/math/log10f.h"
#include "shared/math/log1p.h"
#include "shared/math/log1pf.h"
#include "shared/math/log2.h"
#include "shared/math/log2f.h"
#include "shared/math/logb.h"
#include "shared/math/logbf.h"
#include "shared/math/logf.h"
#include "shared/math/lrint.h"
#include "shared/math/lrintf.h"
#include "shared/math/lround.h"
#include "shared/math/lroundf.h"
#include "shared/math/modf.h"
#include "shared/math/modff.h"
#include "shared/math/nan.h"
#include "shared/math/nanf.h"
#include "shared/math/nearbyint.h"
#include "shared/math/nearbyintf.h"
#include "shared/math/nextafter.h"
#include "shared/math/nextafterf.h"
#include "shared/math/nexttoward.h"
#include "shared/math/nexttowardf.h"
#include "shared/math/pow.h"
#include "shared/math/powf.h"
#include "shared/math/remainder.h"
#include "shared/math/remainderf.h"
#include "shared/math/remquo.h"
#include "shared/math/remquof.h"
#include "shared/math/rint.h"
#include "shared/math/rintf.h"
#include "shared/math/round.h"
#include "shared/math/roundf.h"
#include "shared/math/scalbln.h"
#include "shared/math/scalblnf.h"
#include "shared/math/scalbn.h"
#include "shared/math/scalbnf.h"
#include "shared/math/sin.h"
#include "shared/math/sinf.h"
#include "shared/math/sinhf.h"
#include "shared/math/sqrt.h"
#include "shared/math/sqrtf.h"
#include "shared/math/tan.h"
#include "shared/math/tanf.h"
#include "shared/math/tanhf.h"
#include "shared/math/trunc.h"
#include "shared/math/truncf.h"

#include <fenv.h>
#include <math.h>

namespace stxlib::windows_libc {

namespace {

namespace shared = LIBC_NAMESPACE::shared;

constexpr double ln2 = 6.93147180559945286227e-01;
constexpr double tiny_limit = 3.7252902984e-09;  // 2^-28
constexpr double large_limit = 268435456.0;      // 2^28
constexpr double exp_overflow = 7.09782712893383973096e+02;
constexpr double hyperbolic_overflow = 7.10475860073943863426e+02;

double overflowed(const double sign) noexcept {
    set_errno(ERANGE);
    static_cast<void>(feraiseexcept(FE_OVERFLOW | FE_INEXACT));
    return shared::copysign(HUGE_VAL, sign);
}

double domain_error() noexcept {
    set_errno(EDOM);
    static_cast<void>(feraiseexcept(FE_INVALID));
    return __builtin_nan("");
}

double pole_error(const double sign) noexcept {
    set_errno(ERANGE);
    static_cast<void>(feraiseexcept(FE_DIVBYZERO));
    return shared::copysign(HUGE_VAL, sign);
}

bool finite(const double x) noexcept {
    const bool result = __builtin_isfinite(x);
    return result;
}

}  // namespace

double sinh_double(const double x) noexcept {
    if (!finite(x)) return x + x;
    const double half = shared::copysign(0.5, x);
    const double a = shared::fabs(x);
    if (a < 22.0) {
        if (a < tiny_limit) return x;
        const double t = shared::expm1(a);
        if (a < 1.0) return half * (2.0 * t - t * t / (t + 1.0));
        return half * (t + t / (t + 1.0));
    }
    if (a < exp_overflow) return half * shared::exp(a);
    if (a <= hyperbolic_overflow) {
        const double w = shared::exp(0.5 * a);
        return (half * w) * w;
    }
    return overflowed(x);
}

double cosh_double(const double x) noexcept {
    if (__builtin_isnan(x)) return x + x;
    const double a = shared::fabs(x);
    if (__builtin_isinf(a)) return a;
    if (a < 0.5 * ln2) {
        const double t = shared::expm1(a);
        const double w = 1.0 + t;
        if (a < 2.77555756156289135106e-17) return w;
        return 1.0 + (t * t) / (w + w);
    }
    if (a < 22.0) {
        const double t = shared::exp(a);
        return 0.5 * t + 0.5 / t;
    }
    if (a < exp_overflow) return 0.5 * shared::exp(a);
    if (a <= hyperbolic_overflow) {
        const double w = shared::exp(0.5 * a);
        return (0.5 * w) * w;
    }
    return overflowed(1.0);
}

double tanh_double(const double x) noexcept {
    if (__builtin_isnan(x)) return x + x;
    const double a = shared::fabs(x);
    double z = 1.0;
    if (a < 22.0) {
        if (a < 2.77555756156289135106e-17) return x;
        if (a >= 1.0) {
            const double t = shared::expm1(a + a);
            z = 1.0 - 2.0 / (t + 2.0);
        } else {
            const double t = shared::expm1(-(a + a));
            z = -t / (t + 2.0);
        }
    } else if (!__builtin_isinf(a)) {
        static_cast<void>(feraiseexcept(FE_INEXACT));
    }
    return shared::copysign(z, x);
}

double asinh_double(const double x) noexcept {
    if (!finite(x)) return x + x;
    const double a = shared::fabs(x);
    if (a < tiny_limit) return x;
    double w = 0.0;
    if (a > large_limit) {
        w = shared::log(a) + ln2;
    } else if (a > 2.0) {
        w = shared::log(2.0 * a + 1.0 / (shared::sqrt(x * x + 1.0) + a));
    } else {
        const double t = x * x;
        w = shared::log1p(a + t / (1.0 + shared::sqrt(1.0 + t)));
    }
    return shared::copysign(w, x);
}

double acosh_double(const double x) noexcept {
    if (__builtin_isnan(x)) return x + x;
    if (x < 1.0) return domain_error();
    if (x >= large_limit) {
        if (__builtin_isinf(x)) return x;
        return shared::log(x) + ln2;
    }
    if (x == 1.0) return 0.0;
    if (x > 2.0) {
        const double t = x * x;
        return shared::log(2.0 * x - 1.0 / (x + shared::sqrt(t - 1.0)));
    }
    const double t = x - 1.0;
    return shared::log1p(t + shared::sqrt(2.0 * t + t * t));
}

double atanh_double(const double x) noexcept {
    if (__builtin_isnan(x)) return x + x;
    const double a = shared::fabs(x);
    if (a > 1.0) return domain_error();
    if (a == 1.0) return pole_error(x);
    if (a < tiny_limit) return x;
    double t = 0.0;
    if (a < 0.5) {
        const double twice = a + a;
        t = 0.5 * shared::log1p(twice + twice * a / (1.0 - a));
    } else {
        t = 0.5 * shared::log1p((a + a) / (1.0 - a));
    }
    return shared::copysign(t, x);
}


namespace {

// erfc at c = 0.5 + k/16 for k = 0..89 as a double-double (high, low), and
// 2/sqrt(pi) exp(-c*c), each from a 420-digit evaluation (the series
// erf(c) = 2/sqrt(pi) exp(-c*c) sum 2^n c^(2n+1) / (1 3 5 ... (2n+1)), with
// pi by Machin's formula), rounded to nearest.
struct ErfcCentre {
    double high;
    double low;
    double slope;
};

constexpr ErfcCentre erfc_centres[] = {
    {0x1.eb02147ce245cp-2, -0x1.5e809f1a31a28p-56, 0x1.c1efca49a5011p-1},  // 0.5
    {0x1.b48eaee924501p-2, 0x1.ab2d71290b7aap-57, 0x1.a5074e2157620p-1},  // 0.5625
    {0x1.81cd2465e1d96p-2, 0x1.f25f4f6fdf70bp-56, 0x1.86e9694134b9ep-1},  // 0.625
    {0x1.52db785a98acap-2, -0x1.8eef7012e8df5p-56, 0x1.681ff24b4ab04p-1},  // 0.6875
    {0x1.27c6d14c5e341p-2, 0x1.3af3434d0eeabp-57, 0x1.492e42d78d2c5p-1},  // 0.75
    {0x1.008c80a24ff10p-2, -0x1.66cf14bcad032p-56, 0x1.2a8dcede3673bp-1},  // 0.8125
    {0x1.ba36dab91c0e9p-3, 0x1.3c896e9a97c59p-58, 0x1.0cab61f084b93p-1},  // 0.875
    {0x1.7aab97a554544p-3, -0x1.a558a46df5f67p-57, 0x1.dfca26f5bbf88p-2},  // 0.9375
    {0x1.4226162fbddd5p-3, -0x1.b40443f6ec34ap-59, 0x1.a911f096fbc26p-2},  // 1.0
    {0x1.1043c1086777dp-3, 0x1.91608a4706a42p-58, 0x1.75a91a7f4d2edp-2},  // 1.0625
    {0x1.c9296beb09cf1p-4, -0x1.5224acd170beep-59, 0x1.45e99bcbb7915p-2},  // 1.125
    {0x1.7d3fa69816db5p-4, 0x1.81ace739008b7p-58, 0x1.1a0dc51a9934dp-2},  // 1.1875
    {0x1.3bcd133aa0ffcp-4, -0x1.89da82345938bp-62, 0x1.e4652fadcb6b2p-3},  // 1.25
    {0x1.03d0ab9273b94p-4, -0x1.1c2fb565dcadep-60, 0x1.9cb5bd549b111p-3},  // 1.3125
    {0x1.a8973c4b5c03ep-5, 0x1.d27662c1d9dc2p-59, 0x1.5ce595c455b0ap-3},  // 1.375
    {0x1.588cf12f4446bp-5, 0x1.3a42831ec7755p-59, 0x1.24a7b84d38971p-3},  // 1.4375
    {0x1.15aaa8ec85205p-5, -0x1.e86ee834da4cep-61, 0x1.e723726b824a9p-4},  // 1.5
    {0x1.bc6c1da1f3121p-6, 0x1.fbf90a59c8999p-60, 0x1.92470a61b6965p-4},  // 1.5625
    {0x1.612d893085125p-6, -0x1.7847afe4f2a7bp-62, 0x1.499d478bca735p-4},  // 1.625
    {0x1.16b24cb8f8f92p-6, -0x1.9d194a11ca30dp-62, 0x1.0bf97e95f2a64p-4},  // 1.6875
    {0x1.b4be201caa4b4p-7, -0x1.6abde927f9cddp-61, 0x1.b055303221015p-5},  // 1.75
    {0x1.53c89d8bb3ddbp-7, -0x1.9e42624e454bfp-63, 0x1.5a08e85af27e0p-5},  // 1.8125
    {0x1.0678442cc256fp-7, -0x1.77b62199d8601p-61, 0x1.12ceb37ff9bc3p-5},  // 1.875
    {0x1.9299afa0246a6p-8, -0x1.e613bc6b0debdp-62, 0x1.b1160991ff737p-6},  // 1.9375
    {0x1.328f5ec350e67p-8, -0x1.ca006412e68d0p-62, 0x1.529b9e8cf9a1ep-6},  // 2.0
    {0x1.cf80d4afc3019p-9, -0x1.6aabfff1e020bp-63, 0x1.06ae13b0d3255p-6},  // 2.0625
    {0x1.5bde729a6b60fp-9, 0x1.999ec7becc5c7p-65, 0x1.94624e78e0fafp-7},  // 2.125
    {0x1.033197ec68c0ep-9, -0x1.b0615fb45c6ffp-63, 0x1.34d7dbc76d7e5p-7},  // 2.1875
    {0x1.7f713f9cc9784p-10, -0x1.4207143202515p-64, 0x1.d4143a9dfe965p-8},  // 2.25
    {0x1.198fd6a0ee7bdp-10, 0x1.78dc7315b06e8p-64, 0x1.5ff2750fe7820p-8},  // 2.3125
    {0x1.9a7c305336484p-11, 0x1.6394dd2ff0093p-65, 0x1.06918b6355624p-8},  // 2.375
    {0x1.29082600643fdp-11, 0x1.8be7e5c848c07p-65, 0x1.84ba3004a50d0p-9},  // 2.4375
    {0x1.aab859b20ac9ep-12, 0x1.88f4ff748376bp-66, 0x1.1d83170fbf6fbp-9},  // 2.5
    {0x1.30439c56dadf6p-12, 0x1.2900671ba2e85p-67, 0x1.a024365f771bdp-10},  // 2.5625
    {0x1.aeb4423e690e7p-13, -0x1.a732e928e4c5dp-68, 0x1.2ce898809244ep-10},  // 2.625
    {0x1.2e984ed53e777p-13, 0x1.9c7db1f96e779p-72, 0x1.afc85e0f82e12p-11},  // 2.6875
    {0x1.a609f7584d32bp-14, 0x1.d92f3f7ab9ef5p-68, 0x1.3360ccd23db3ap-11},  // 2.75
    {0x1.2422ed95a3235p-14, -0x1.8174270a3a7eap-68, 0x1.b23a5a23e4210p-12},  // 2.8125
    {0x1.916f7c5f2f764p-15, 0x1.84e95673c70a1p-70, 0x1.30538fbb77ecdp-12},  // 2.875
    {0x1.11c3bed8e716ap-15, -0x1.899ad47c9a36bp-70, 0x1.a740684026555p-13},  // 2.9375
    {0x1.729df6503422ap-16, 0x1.784ca4c429a15p-73, 0x1.2408e9ba3327fp-13},  // 3.0
    {0x1.f1febf7a916aap-17, 0x1.b7c360a6e4aeap-72, 0x1.8fdc1b2dcf7b9p-14},  // 3.0625
    {0x1.4c144d984e1b8p-17, 0x1.2d1f7068bf3fbp-74, 0x1.0f9e1b4dd36dfp-14},  // 3.125
    {0x1.b792bbc489b04p-18, -0x1.a99758b268f91p-73, 0x1.6e2367dc27f95p-15},  // 3.1875
    {0x1.20c1303550f0ep-18, -0x1.20ee80d2c8d09p-73, 0x1.e9b5e8d00ce77p-16},  // 3.25
    {0x1.7885ce9f67cdbp-19, -0x1.004a4c0a6b8a9p-73, 0x1.44f21e49054f2p-16},  // 3.3125
    {0x1.e749309831666p-20, -0x1.76172989e68aep-76, 0x1.abe09e9144b5ep-17},  // 3.375
    {0x1.38f2e86f38216p-20, -0x1.04a7333baf0fdp-74, 0x1.1783ceac28910p-17},  // 3.4375
    {0x1.8ef2a9a18d857p-21, -0x1.2d76dc03e80a5p-75, 0x1.6a597219a93dap-18},  // 3.5
    {0x1.f8c0c2e2ce8dep-22, 0x1.ac2e9d31bb2d7p-76, 0x1.d21397ead99cbp-19},  // 3.5625
    {0x1.3ce784b411931p-22, -0x1.8c77157062626p-76, 0x1.296a70f414053p-19},  // 3.625
    {0x1.8aee4cd06ec1bp-23, -0x1.519d0e06052c4p-79, 0x1.789fb715aae95p-20},  // 3.6875
    {0x1.e87470e4f4246p-24, -0x1.cafa3aa5b4314p-82, 0x1.d9371e2ff7c35p-21},  // 3.75
    {0x1.2bc82ab9d2302p-24, 0x1.4b5a3c94128b3p-78, 0x1.26f9df8519bd7p-21},  // 3.8125
    {0x1.6d3126d74b6ccp-25, -0x1.301eb5249fe1dp-79, 0x1.6ce1aa3fd7bddp-22},  // 3.875
    {0x1.b9823c51276e1p-26, -0x1.a2e44396d39b5p-80, 0x1.bfd7555a3bd68p-23},  // 3.9375
    {0x1.08ddd13bd35e7p-26, -0x1.615db40319381p-80, 0x1.10b1488aeb235p-23},  // 4.0
    {0x1.3b62b6aafb0c8p-27, -0x1.6da080c6bf63dp-82, 0x1.4980cb3c80949p-24},  // 4.0625
    {0x1.74b179d1eba81p-28, -0x1.83473776fe2fcp-82, 0x1.8b0cfce0579e0p-25},  // 4.125
    {0x1.b512a1fb1d8fcp-29, 0x1.9aa5e17595859p-84, 0x1.d5f3a8dea7357p-26},  // 4.1875
    {0x1.fcae93fb7323cp-30, 0x1.35a3596692c9cp-84, 0x1.155a09065d4f7p-26},  // 4.25
    {0x1.25c354b26cb4ep-30, -0x1.683677f351cc5p-84, 0x1.44d26de513197p-27},  // 4.3125
    {0x1.50b75c536f927p-31, -0x1.3c10e160b737ep-89, 0x1.7974e743dea3dp-28},  // 4.375
    {0x1.7f03b935e8e3ap-32, -0x1.dec27620c6d2dp-86, 0x1.b334fac4b9f99p-29},  // 4.4375
    {0x1.b05cfe2e99435p-33, -0x1.a071ed80552c6p-87, 0x1.f1e3523b41d7dp-30},  // 4.5
    {0x1.e45a9790460c1p-34, 0x1.a06cff54da2eap-88, 0x1.1a94ff571654fp-30},  // 4.5625
    {0x1.0d3b35021d695p-34, -0x1.42a25e7a42894p-89, 0x1.3e44e45301b92p-31},  // 4.625
    {0x1.2906cb94eb40dp-35, -0x1.c0660ecf7e5b9p-91, 0x1.63ac6b4edc88ep-32},  // 4.6875
    {0x1.453141082302ap-36, -0x1.1a101007d8742p-90, 0x1.8a61745ec7d1dp-33},  // 4.75
    {0x1.61500f5293f06p-37, -0x1.0e1405b5fdf78p-94, 0x1.b1e5acf351d87p-34},  // 4.8125
    {0x1.7cef42e9a617dp-38, 0x1.22a7daf8a3e2fp-92, 0x1.d9a880f306bd8p-35},  // 4.875
    {0x1.97945aa1c9c35p-39, -0x1.baf2404348f92p-93, 0x1.0084ff125639dp-35},  // 4.9375
    {0x1.b0c1a759f7739p-40, -0x1.b28568855c7a1p-94, 0x1.13af4f04f9998p-36},  // 5.0
    {0x1.c7fa0c7e3bac7p-41, -0x1.fbfe69f39a91ap-96, 0x1.25f9ee0b923dcp-37},  // 5.0625
    {0x1.dcc4fabf32f1cp-42, -0x1.748a050f39acfp-96, 0x1.370ab8327af5ep-38},  // 5.125
    {0x1.eeb27891d2bb3p-43, -0x1.71d1156d4afcep-97, 0x1.46897d4b69fc6p-39},  // 5.1875
    {0x1.fd5f08ad2b29ap-44, 0x1.e5b1d0c5bf934p-99, 0x1.5422ef5d8949dp-40},  // 5.25
    {0x1.043b9f1621ff3p-44, -0x1.8a2177f602255p-100, 0x1.5f8b87a31bd85p-41},  // 5.3125
    {0x1.07dd6833bb380p-45, -0x1.63b11e0c47d2ap-99, 0x1.68823e52970bep-42},  // 5.375
    {0x1.097f82fc04025p-46, -0x1.22acca5ce58afp-103, 0x1.6ed2f2515e933p-43},  // 5.4375
    {0x1.09182b326b229p-47, -0x1.22e85b13a8e1dp-102, 0x1.7258610b3b233p-44},  // 5.5
    {0x1.06a996198f06fp-48, -0x1.2c3e9e8be3eb3p-102, 0x1.72fd93e036cdcp-45},  // 5.5625
    {0x1.0241de6c31e5bp-49, -0x1.636c6dd3916b0p-103, 0x1.70beaf9c7ffb6p-46},  // 5.625
    {0x1.f7f4f88751db4p-51, 0x1.4d9ca78674d69p-107, 0x1.6ba91ac734786p-47},  // 5.6875
    {0x1.e7eea02e4ed88p-52, -0x1.824cc1e2339a2p-106, 0x1.63daf8b4b1e0cp-48},  // 5.75
    {0x1.d4ca9b634ecbap-53, 0x1.7013429c9e27ap-110, 0x1.5982008db1304p-49},  // 5.8125
    {0x1.bef1b1a12823ep-54, -0x1.b1807c3b357d3p-108, 0x1.4cd9c04158cd7p-50},  // 5.875
    {0x1.a6d7d18831888p-55, -0x1.69240b604f20ep-111, 0x1.3e296303b2297p-51},  // 5.9375
    {0x1.8cf81557d20b6p-56, 0x1.a7fff0cc732c0p-112, 0x1.2dc119095729fp-52},  // 6.0
    {0x1.71d0b55b79b86p-57, 0x1.703cbce8413efp-113, 0x1.1bf74244aed5ap-53},  // 6.0625
};

constexpr double two_over_sqrt_pi_high = 0x1.20dd750429b6dp+0;
constexpr double two_over_sqrt_pi_low = 0x1.1ae3a914fed80p-56;
constexpr double one_over_sqrt_pi = 0x1.20dd750429b6dp-1;

// erf for |x| < 0.5: 2/sqrt(pi) (x + the alternating Taylor tail), the
// constant applied as a double-double. Within 0.7 ulp (prototype, below).
double erf_small(const double x) noexcept {
    const double square = x * x;
    double term = x;
    double tail = 0.0;
    for (int n = 1; n < 40; ++n) {
        term = -term * square / n;
        const double part = term / (2 * n + 1);
        tail = tail + part;
        if (shared::fabs(part) < shared::fabs(x) * 0x1p-60) break;
    }
    return shared::fma(two_over_sqrt_pi_high, x, two_over_sqrt_pi_high * tail + two_over_sqrt_pi_low * x);
}

// erfc for 0.5 <= a < 6: the Taylor series about the nearest centre c of
// erfc_centres. The n-th derivative of erfc at c is
// (-1)^n 2/sqrt(pi) exp(-c*c) H_(n-1)(c), with the Hermite recurrence
// H_(n+1) = 2c H_n - 2n H_(n-1); |a - c| <= 1/32. Within 1.3 ulp.
double erfc_middle(const double a) noexcept {
    const int index = static_cast<int>((a - 0.5) * 16.0 + 0.5);
    const ErfcCentre& centre = erfc_centres[index];
    const double c = 0.5 + index * 0.0625;
    const double h = a - c;
    double hermite_previous = 1.0;    // H_0
    double hermite = 2.0 * c;         // H_1
    double power = h;                 // h^n / n!
    double total = -centre.slope * h; // n = 1
    for (int n = 2; n < 30; ++n) {
        power = power * h / n;
        if (n > 2) {
            const double next = 2.0 * c * hermite - 2.0 * (n - 2) * hermite_previous;
            hermite_previous = hermite;
            hermite = next;
        }
        const double part = (n % 2 == 1 ? -centre.slope : centre.slope) * hermite * power;
        total = total + part;
        if (shared::fabs(part) < centre.high * 0x1p-60) break;
    }
    return centre.high + (centre.low + total);
}

// exp(-a*a) with the square's rounding error folded back in.
double exp_minus_square(const double a) noexcept {
    const double square = a * a;
    const double error = shared::fma(a, a, -square);
    return shared::exp(-square) * (1.0 - error);
}

// erfc for 6 <= a < 27.3: Laplace's continued fraction
// erfc(a) = exp(-a*a)/sqrt(pi) / (a + (1/2)/(a + 1/(a + (3/2)/(a + ...)))),
// evaluated from depth 50 up. Within 2.6 ulp; below 2^-1022 the result is
// subnormal and keeps the bits exp's subnormal result has.
double erfc_large(const double a) noexcept {
    double fraction = a;
    for (int n = 50; n > 0; --n) fraction = a + (n * 0.5) / fraction;
    return exp_minus_square(a) * one_over_sqrt_pi / fraction;
}

double erfc_underflowed() noexcept {
    set_errno(ERANGE);
    static_cast<void>(feraiseexcept(FE_UNDERFLOW | FE_INEXACT));
    return 0.0;
}

}  // namespace

// erf and erfc in double. llvm-libc 23.1.7 has erff but no double erf or
// erfc (nor erfcf); these were prototyped in Python's IEEE doubles against a
// 420-digit reference (random and edge arguments over [-27, 27]): erf within
// 0.8 ulp, erfc within 1.3 ulp below 6 and 2.6 ulp from 6 to the underflow.
double erf_double(const double x) noexcept {
    if (__builtin_isnan(x)) return x + x;
    const double a = shared::fabs(x);
    if (a < 0.5) return erf_small(x);
    const double result = a < 6.0 ? 1.0 - erfc_middle(a) : 1.0;
    return shared::copysign(result, x);
}

double erfc_double(const double x) noexcept {
    if (__builtin_isnan(x)) return x + x;
    const double a = shared::fabs(x);
    if (a < 0.5) return 1.0 - erf_small(x);
    double upper = 0.0;
    if (a < 6.0) {
        upper = erfc_middle(a);
    } else if (a < 27.3) {
        upper = erfc_large(a);
    } else if (x > 0.0) {
        return erfc_underflowed();
    }
    return x < 0.0 ? 2.0 - upper : upper;
}

}  // namespace stxlib::windows_libc

namespace libc = stxlib::windows_libc;

extern "C" {

double __cdecl acos(const double x) {
    return LIBC_NAMESPACE::shared::acos(x);
}

float __cdecl acosf(const float x) {
    return LIBC_NAMESPACE::shared::acosf(x);
}

double __cdecl asin(const double x) {
    return LIBC_NAMESPACE::shared::asin(x);
}

float __cdecl asinf(const float x) {
    return LIBC_NAMESPACE::shared::asinf(x);
}

double __cdecl atan(const double x) {
    return LIBC_NAMESPACE::shared::atan(x);
}

float __cdecl atanf(const float x) {
    return LIBC_NAMESPACE::shared::atanf(x);
}

double __cdecl atan2(const double y, const double x) {
    return LIBC_NAMESPACE::shared::atan2(y, x);
}

float __cdecl atan2f(const float y, const float x) {
    return LIBC_NAMESPACE::shared::atan2f(y, x);
}

double __cdecl cos(const double x) {
    return LIBC_NAMESPACE::shared::cos(x);
}

float __cdecl cosf(const float x) {
    return LIBC_NAMESPACE::shared::cosf(x);
}

double __cdecl sin(const double x) {
    return LIBC_NAMESPACE::shared::sin(x);
}

float __cdecl sinf(const float x) {
    return LIBC_NAMESPACE::shared::sinf(x);
}

double __cdecl tan(const double x) {
    return LIBC_NAMESPACE::shared::tan(x);
}

float __cdecl tanf(const float x) {
    return LIBC_NAMESPACE::shared::tanf(x);
}

double __cdecl acosh(const double x) {
    return libc::acosh_double(x);
}

float __cdecl acoshf(const float x) {
    return LIBC_NAMESPACE::shared::acoshf(x);
}

double __cdecl asinh(const double x) {
    return libc::asinh_double(x);
}

float __cdecl asinhf(const float x) {
    return LIBC_NAMESPACE::shared::asinhf(x);
}

double __cdecl atanh(const double x) {
    return libc::atanh_double(x);
}

float __cdecl atanhf(const float x) {
    return LIBC_NAMESPACE::shared::atanhf(x);
}

double __cdecl cosh(const double x) {
    return libc::cosh_double(x);
}

float __cdecl coshf(const float x) {
    return LIBC_NAMESPACE::shared::coshf(x);
}

double __cdecl sinh(const double x) {
    return libc::sinh_double(x);
}

float __cdecl sinhf(const float x) {
    return LIBC_NAMESPACE::shared::sinhf(x);
}

double __cdecl tanh(const double x) {
    return libc::tanh_double(x);
}

float __cdecl tanhf(const float x) {
    return LIBC_NAMESPACE::shared::tanhf(x);
}

double __cdecl erf(const double x) {
    return libc::erf_double(x);
}

float __cdecl erff(const float x) {
    return LIBC_NAMESPACE::shared::erff(x);
}

double __cdecl erfc(const double x) {
    return libc::erfc_double(x);
}

// Rounded from the double result: at most one float ulp from the correctly
// rounded value where the double lands on a float rounding boundary.
float __cdecl erfcf(const float x) {
    return static_cast<float>(libc::erfc_double(x));
}

double __cdecl exp(const double x) {
    return LIBC_NAMESPACE::shared::exp(x);
}

float __cdecl expf(const float x) {
    return LIBC_NAMESPACE::shared::expf(x);
}

double __cdecl exp2(const double x) {
    return LIBC_NAMESPACE::shared::exp2(x);
}

float __cdecl exp2f(const float x) {
    return LIBC_NAMESPACE::shared::exp2f(x);
}

double __cdecl expm1(const double x) {
    return LIBC_NAMESPACE::shared::expm1(x);
}

float __cdecl expm1f(const float x) {
    return LIBC_NAMESPACE::shared::expm1f(x);
}

double __cdecl frexp(const double x, int* const exponent) {
    return LIBC_NAMESPACE::shared::frexp(x, exponent);
}

float __cdecl frexpf(const float x, int* const exponent) {
    return LIBC_NAMESPACE::shared::frexpf(x, exponent);
}

int __cdecl ilogb(const double x) {
    return LIBC_NAMESPACE::shared::ilogb(x);
}

int __cdecl ilogbf(const float x) {
    return LIBC_NAMESPACE::shared::ilogbf(x);
}

double __cdecl ldexp(const double x, const int exponent) {
    return LIBC_NAMESPACE::shared::ldexp(x, exponent);
}

float __cdecl ldexpf(const float x, const int exponent) {
    return LIBC_NAMESPACE::shared::ldexpf(x, exponent);
}

double __cdecl log(const double x) {
    return LIBC_NAMESPACE::shared::log(x);
}

float __cdecl logf(const float x) {
    return LIBC_NAMESPACE::shared::logf(x);
}

double __cdecl log10(const double x) {
    return LIBC_NAMESPACE::shared::log10(x);
}

float __cdecl log10f(const float x) {
    return LIBC_NAMESPACE::shared::log10f(x);
}

double __cdecl log1p(const double x) {
    return LIBC_NAMESPACE::shared::log1p(x);
}

float __cdecl log1pf(const float x) {
    return LIBC_NAMESPACE::shared::log1pf(x);
}

double __cdecl log2(const double x) {
    return LIBC_NAMESPACE::shared::log2(x);
}

float __cdecl log2f(const float x) {
    return LIBC_NAMESPACE::shared::log2f(x);
}

double __cdecl logb(const double x) {
    return LIBC_NAMESPACE::shared::logb(x);
}

float __cdecl logbf(const float x) {
    return LIBC_NAMESPACE::shared::logbf(x);
}

double __cdecl modf(const double x, double* const integral) {
    return LIBC_NAMESPACE::shared::modf(x, integral);
}

float __cdecl modff(const float x, float* const integral) {
    return LIBC_NAMESPACE::shared::modff(x, integral);
}

double __cdecl scalbn(const double x, const int exponent) {
    return LIBC_NAMESPACE::shared::scalbn(x, exponent);
}

float __cdecl scalbnf(const float x, const int exponent) {
    return LIBC_NAMESPACE::shared::scalbnf(x, exponent);
}

double __cdecl scalbln(const double x, const long exponent) {
    return LIBC_NAMESPACE::shared::scalbln(x, exponent);
}

float __cdecl scalblnf(const float x, const long exponent) {
    return LIBC_NAMESPACE::shared::scalblnf(x, exponent);
}

double __cdecl cbrt(const double x) {
    return LIBC_NAMESPACE::shared::cbrt(x);
}

float __cdecl cbrtf(const float x) {
    return LIBC_NAMESPACE::shared::cbrtf(x);
}

double __cdecl fabs(const double x) {
    return LIBC_NAMESPACE::shared::fabs(x);
}

float __cdecl fabsf(const float x) {
    return LIBC_NAMESPACE::shared::fabsf(x);
}

double __cdecl hypot(const double x, const double y) {
    return LIBC_NAMESPACE::shared::hypot(x, y);
}

float __cdecl hypotf(const float x, const float y) {
    return LIBC_NAMESPACE::shared::hypotf(x, y);
}

double __cdecl pow(const double x, const double y) {
    return LIBC_NAMESPACE::shared::pow(x, y);
}

float __cdecl powf(const float x, const float y) {
    return LIBC_NAMESPACE::shared::powf(x, y);
}

double __cdecl sqrt(const double x) {
    return LIBC_NAMESPACE::shared::sqrt(x);
}

float __cdecl sqrtf(const float x) {
    return LIBC_NAMESPACE::shared::sqrtf(x);
}

double __cdecl ceil(const double x) {
    return LIBC_NAMESPACE::shared::ceil(x);
}

float __cdecl ceilf(const float x) {
    return LIBC_NAMESPACE::shared::ceilf(x);
}

double __cdecl floor(const double x) {
    return LIBC_NAMESPACE::shared::floor(x);
}

float __cdecl floorf(const float x) {
    return LIBC_NAMESPACE::shared::floorf(x);
}

double __cdecl nearbyint(const double x) {
    return LIBC_NAMESPACE::shared::nearbyint(x);
}

float __cdecl nearbyintf(const float x) {
    return LIBC_NAMESPACE::shared::nearbyintf(x);
}

double __cdecl rint(const double x) {
    return LIBC_NAMESPACE::shared::rint(x);
}

float __cdecl rintf(const float x) {
    return LIBC_NAMESPACE::shared::rintf(x);
}

long __cdecl lrint(const double x) {
    return LIBC_NAMESPACE::shared::lrint(x);
}

long __cdecl lrintf(const float x) {
    return LIBC_NAMESPACE::shared::lrintf(x);
}

long long __cdecl llrint(const double x) {
    return LIBC_NAMESPACE::shared::llrint(x);
}

long long __cdecl llrintf(const float x) {
    return LIBC_NAMESPACE::shared::llrintf(x);
}

double __cdecl round(const double x) {
    return LIBC_NAMESPACE::shared::round(x);
}

float __cdecl roundf(const float x) {
    return LIBC_NAMESPACE::shared::roundf(x);
}

long __cdecl lround(const double x) {
    return LIBC_NAMESPACE::shared::lround(x);
}

long __cdecl lroundf(const float x) {
    return LIBC_NAMESPACE::shared::lroundf(x);
}

long long __cdecl llround(const double x) {
    return LIBC_NAMESPACE::shared::llround(x);
}

long long __cdecl llroundf(const float x) {
    return LIBC_NAMESPACE::shared::llroundf(x);
}

double __cdecl trunc(const double x) {
    return LIBC_NAMESPACE::shared::trunc(x);
}

float __cdecl truncf(const float x) {
    return LIBC_NAMESPACE::shared::truncf(x);
}

double __cdecl fmod(const double x, const double y) {
    return LIBC_NAMESPACE::shared::fmod(x, y);
}

float __cdecl fmodf(const float x, const float y) {
    return LIBC_NAMESPACE::shared::fmodf(x, y);
}

double __cdecl remainder(const double x, const double y) {
    return LIBC_NAMESPACE::shared::remainder(x, y);
}

float __cdecl remainderf(const float x, const float y) {
    return LIBC_NAMESPACE::shared::remainderf(x, y);
}

double __cdecl remquo(const double x, const double y, int* const quotient) {
    return LIBC_NAMESPACE::shared::remquo(x, y, quotient);
}

float __cdecl remquof(const float x, const float y, int* const quotient) {
    return LIBC_NAMESPACE::shared::remquof(x, y, quotient);
}

double __cdecl copysign(const double x, const double y) {
    return LIBC_NAMESPACE::shared::copysign(x, y);
}

float __cdecl copysignf(const float x, const float y) {
    return LIBC_NAMESPACE::shared::copysignf(x, y);
}

double __cdecl nan(const char* const tag) {
    return LIBC_NAMESPACE::shared::nan(tag);
}

float __cdecl nanf(const char* const tag) {
    return LIBC_NAMESPACE::shared::nanf(tag);
}

double __cdecl nextafter(const double x, const double y) {
    return LIBC_NAMESPACE::shared::nextafter(x, y);
}

float __cdecl nextafterf(const float x, const float y) {
    return LIBC_NAMESPACE::shared::nextafterf(x, y);
}

double __cdecl nexttoward(const double x, const long double y) {
    return LIBC_NAMESPACE::shared::nexttoward(x, y);
}

float __cdecl nexttowardf(const float x, const long double y) {
    return LIBC_NAMESPACE::shared::nexttowardf(x, y);
}

double __cdecl fdim(const double x, const double y) {
    return LIBC_NAMESPACE::shared::fdim(x, y);
}

float __cdecl fdimf(const float x, const float y) {
    return LIBC_NAMESPACE::shared::fdimf(x, y);
}

double __cdecl fmax(const double x, const double y) {
    return LIBC_NAMESPACE::shared::fmax(x, y);
}

float __cdecl fmaxf(const float x, const float y) {
    return LIBC_NAMESPACE::shared::fmaxf(x, y);
}

double __cdecl fmin(const double x, const double y) {
    return LIBC_NAMESPACE::shared::fmin(x, y);
}

float __cdecl fminf(const float x, const float y) {
    return LIBC_NAMESPACE::shared::fminf(x, y);
}

double __cdecl fma(const double x, const double y, const double z) {
    return LIBC_NAMESPACE::shared::fma(x, y, z);
}

float __cdecl fmaf(const float x, const float y, const float z) {
    return LIBC_NAMESPACE::shared::fmaf(x, y, z);
}

float __cdecl _hypotf(const float x, const float y) {
    return LIBC_NAMESPACE::shared::hypotf(x, y);
}

double __cdecl _hypot(const double x, const double y) {
    return LIBC_NAMESPACE::shared::hypot(x, y);
}

int __cdecl _finite(const double x) {
    const int result = __builtin_isfinite(x) ? 1 : 0;
    return result;
}

int __cdecl _isnan(const double x) {
    const int result = __builtin_isnan(x) ? 1 : 0;
    return result;
}

double __cdecl _copysign(const double x, const double y) {
    return LIBC_NAMESPACE::shared::copysign(x, y);
}

double __cdecl _chgsign(const double x) {
    return -x;
}

}  // extern "C"
