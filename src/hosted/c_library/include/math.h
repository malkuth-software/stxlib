/* STXlib's math.h, used on every target (owner: "if math.h can differ on
 * platforms, then we shall have our own math.h globally"; "it shall also
 * define other constants such are practical and useful").
 *
 * Where the functions come from:
 * - x86_64-pc-windows-msvc (STXlib's own C library headers, found through
 *   the forwarding math.h in src/hosted/windows/crt/include): STXlib's own
 *   declarations (stxlib_math_ucrt.h). Every double function is
 *   ucrtbase.dll's; a float function is ucrtbase.dll's where it exports
 *   one, else STXlib's inline form over the double one; every long double
 *   function is STXlib's inline form (long double is double there).
 * - macOS: the host's, libsystem_m through Apple's <math.h>.
 * - Linux: the host's, glibc's libm through glibc's <math.h>.
 * - FreeBSD: the host's, msun (libm) through FreeBSD's <math.h>.
 * - Emscripten: the host's, the musl-derived libc in Emscripten's sysroot
 *   (its libm is part of libc) through its <math.h>.
 * On the hosted targets this header comes first and reaches the host's
 * through #include_next, so the host's declarations, classification macros
 * and FP_* values stay the host's; only the constants below are added
 * where the host left them out, with the values glibc uses.
 *
 * libc++: <cmath> includes <math.h>; libc++'s own math.h reaches the C
 * library's through #include_next. Found before libc++'s (an include
 * directory searched ahead of the toolchain's C++ headers), this header's
 * #include_next reaches libc++'s math.h, which reaches the host's; found
 * after it, libc++'s #include_next reaches this header, which reaches the
 * host's. Either way libc++'s math.h is included once and the C library's
 * last, as <cmath> requires. On Windows the C library's math.h is the end
 * of that chain: this header includes no other math.h there.
 *
 * The constants are visible unless the translation unit asks for strict ISO
 * C or C++ with no feature-test macro that allows more (glibc hides them the
 * same way: __USE_MISC || __USE_XOPEN), or under _USE_MATH_DEFINES (the
 * Windows convention). Each is defined only where the host has not defined
 * it already.
 */
#ifndef STXLIB_MATH_H
#define STXLIB_MATH_H

#if defined(_WIN32) && defined(__has_include)
#if __has_include(<stxlib_crt_common.h>)
#define _STXLIB_MATH_OWN_CRT 1
#endif
#endif

#if defined(_STXLIB_MATH_OWN_CRT)
#include <stxlib_math_ucrt.h>
#else
#include_next <math.h>
#endif

#if !defined(__STRICT_ANSI__) || defined(_DEFAULT_SOURCE) || defined(_GNU_SOURCE) || defined(_BSD_SOURCE) || \
    defined(_XOPEN_SOURCE) || defined(_DARWIN_C_SOURCE) || defined(_USE_MATH_DEFINES)

/* XSI's constants (POSIX.1-2017 <math.h>), double. */
#ifndef M_E
#define M_E 2.7182818284590452354 /* e */
#endif
#ifndef M_LOG2E
#define M_LOG2E 1.4426950408889634074 /* log_2 e */
#endif
#ifndef M_LOG10E
#define M_LOG10E 0.43429448190325182765 /* log_10 e */
#endif
#ifndef M_LN2
#define M_LN2 0.69314718055994530942 /* log_e 2 */
#endif
#ifndef M_LN10
#define M_LN10 2.30258509299404568402 /* log_e 10 */
#endif
#ifndef M_PI
#define M_PI 3.14159265358979323846 /* pi */
#endif
#ifndef M_PI_2
#define M_PI_2 1.57079632679489661923 /* pi/2 */
#endif
#ifndef M_PI_4
#define M_PI_4 0.78539816339744830962 /* pi/4 */
#endif
#ifndef M_1_PI
#define M_1_PI 0.31830988618379067154 /* 1/pi */
#endif
#ifndef M_2_PI
#define M_2_PI 0.63661977236758134308 /* 2/pi */
#endif
#ifndef M_2_SQRTPI
#define M_2_SQRTPI 1.12837916709551257390 /* 2/sqrt(pi) */
#endif
#ifndef M_SQRT2
#define M_SQRT2 1.41421356237309504880 /* sqrt(2) */
#endif
#ifndef M_SQRT1_2
#define M_SQRT1_2 0.70710678118654752440 /* 1/sqrt(2) */
#endif

/* The same as float, glibc's names (2.35, after C23's proposal). */
#ifndef M_Ef
#define M_Ef 2.7182818284590452354f
#endif
#ifndef M_LOG2Ef
#define M_LOG2Ef 1.4426950408889634074f
#endif
#ifndef M_LOG10Ef
#define M_LOG10Ef 0.43429448190325182765f
#endif
#ifndef M_LN2f
#define M_LN2f 0.69314718055994530942f
#endif
#ifndef M_LN10f
#define M_LN10f 2.30258509299404568402f
#endif
#ifndef M_PIf
#define M_PIf 3.14159265358979323846f
#endif
#ifndef M_PI_2f
#define M_PI_2f 1.57079632679489661923f
#endif
#ifndef M_PI_4f
#define M_PI_4f 0.78539816339744830962f
#endif
#ifndef M_1_PIf
#define M_1_PIf 0.31830988618379067154f
#endif
#ifndef M_2_PIf
#define M_2_PIf 0.63661977236758134308f
#endif
#ifndef M_2_SQRTPIf
#define M_2_SQRTPIf 1.12837916709551257390f
#endif
#ifndef M_SQRT2f
#define M_SQRT2f 1.41421356237309504880f
#endif
#ifndef M_SQRT1_2f
#define M_SQRT1_2f 0.70710678118654752440f
#endif

/* The same as long double, glibc's names and digits (enough for a
 * 113-bit significand). */
#ifndef M_El
#define M_El 2.718281828459045235360287471352662498L
#endif
#ifndef M_LOG2El
#define M_LOG2El 1.442695040888963407359924681001892137L
#endif
#ifndef M_LOG10El
#define M_LOG10El 0.434294481903251827651128918916605082L
#endif
#ifndef M_LN2l
#define M_LN2l 0.693147180559945309417232121458176568L
#endif
#ifndef M_LN10l
#define M_LN10l 2.302585092994045684017991454684364208L
#endif
#ifndef M_PIl
#define M_PIl 3.141592653589793238462643383279502884L
#endif
#ifndef M_PI_2l
#define M_PI_2l 1.570796326794896619231321691639751442L
#endif
#ifndef M_PI_4l
#define M_PI_4l 0.785398163397448309615660845819875721L
#endif
#ifndef M_1_PIl
#define M_1_PIl 0.318309886183790671537767526745028724L
#endif
#ifndef M_2_PIl
#define M_2_PIl 0.636619772367581343075535053490057448L
#endif
#ifndef M_2_SQRTPIl
#define M_2_SQRTPIl 1.128379167095512573896158903121545172L
#endif
#ifndef M_SQRT2l
#define M_SQRT2l 1.414213562373095048801688724209698079L
#endif
#ifndef M_SQRT1_2l
#define M_SQRT1_2l 0.707106781186547524400844362104849039L
#endif

/* The largest finite float (glibc and Apple: XSI's MAXFLOAT). */
#ifndef MAXFLOAT
#define MAXFLOAT 3.40282346638528859812e+38F
#endif

#endif /* constants */

#endif /* STXLIB_MATH_H */
