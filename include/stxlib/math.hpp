#pragma once

// Owned transcendental functions. GUI.Forms and its consumers call these
// instead of <cmath>'s, whose results differ between C libraries. Copied
// from stx_auxlib's include/stx_auxlib/math.hpp at b6e330a with the
// kernels of src/math/ (now src/algorithms/math/): names and paths
// changed, every computation and stated bound unchanged (PROVENANCE.md,
// batch 3c5).
//
// Contract shared by every function here:
// - Results are the same bits on every architecture and compiler. The
//   definitions live in src/algorithms/math/ and compile only with STXlib's own
//   flags, which switch floating-point contraction off; a consumer's flags
//   (fused multiply-add, -ffp-contract=fast) never reach them. The one exact
//   product they use is exact whether formed by a hardware fma or by
//   Dekker's split.
// - Accuracy is stated per function, measured against the double-double
//   references in tests/reference/wide.hpp (tests/math_tests.cpp). The
//   exhaustive counts, sample counts and the sincos certificate below were
//   run on stx_auxlib's build of these same kernels; STXlib's build reruns
//   the frozen-hash tests in ctest, and proofs/REPORT.md (batch 3c5) says
//   which of the larger runs have been repeated on it.
// - Rare inputs leave the fast path through one compare. Every function
//   owns every input; none returns the C++ library's result.
// - No subnormals (STXlib batch 3c8; owner decision 2026-11-13, notes
//   decisions/2026-11-13-locals-float-mutability.md, "Subnormals"): every
//   subnormal argument is read as zero of its sign, and a result that
//   would be subnormal is returned as zero of its sign, so no function here
//   accepts or returns a subnormal value. "Would be subnormal" means the
//   kernel's rounded result is below the smallest normal (2^-126 for float,
//   2^-1022 for double); where a kernel is not correctly rounded, its own
//   rounding decides between zero and the smallest normal for an exact
//   result within an ulp of it. The rule is applied in software, on the
//   bits; the floating-point environment (flush-to-zero, denormals-are-zero,
//   rounding mode, flags) is never changed. The accuracy stated below is
//   for normal results of normal or zero arguments; the subnormal outcomes
//   each function lists follow from this rule. Zero, infinite and NaN
//   values are unaffected. The bits below the rule are stx_auxlib's.

namespace stxlib::math {

// Kernel paths. pow, the float logarithms, float hypot, and sin, cos and tan
// of a double each have two kernels in every build: today's and a region
// kernel. A build switch chooses the one these functions take (CMake options
// STXLIB_MATH_REGION_POW_DOUBLE, _POW_FLOAT, _LOG_FLOAT, _HYPOT_FLOAT,
// _TRIG_DOUBLE; defaults, the faster path at today's accuracy by the R2
// bench: region for sin, cos and tan of a double, today's for the rest). The contracts below state each path's
// accuracy where they differ; everything else (special values, the
// subnormal rule, refusals) is the same on both paths.

// Angles for sin, cos and tan are supported up to |x| = 2^32 radians;
// larger angles, infinities and NaN are refused with NaN. No GUI.Forms use
// needs more (a full turn is 6.28): a phase that grows without bound must
// reset itself or use its own reduction.
//
// sin and cos of a float, correctly rounded for every float with
// 2^-27 <= |x| <= 2^32, proved (tools/math/sincos_float_screen.py: a proved
// error bound, every one of the 989,855,746 floats screened against it, the
// 44 it leaves decided exactly); below 2^-27 sin = x and cos = 1, also
// correctly rounded. A subnormal angle
// gives sin = zero of its sign and cos = 1.
struct sincos_t final {
    void operator()(float angle, float& s, float& c) const noexcept;

    // sin and cos of a double, within 0.51 ulp for every double 2^-27 <= |x| <=
    // 2^32 on both paths: proved, not sampled. Today's kernel:
    // tools/math/sincos_certificate.py (the worst-case remainders of every
    // binade, the rotation's interval error analysis and the reduction's exact
    // error bound); the largest error measured over 120 million sampled inputs
    // is 0.500415 ulp, and about 1 in 18,000 results is not the correctly
    // rounded double. Region kernel (the default): the same proof with its own
    // reduction below 2^6 and polynomial chains,
    // tools/math/trig_region_certificate.py; not yet measured. Below 2^-27 sin = x and cos = 1 (correctly
    // rounded, sign of zero kept); a subnormal x gives sin = zero of its sign
    // and cos = 1. No angle in [2^-27, 2^32] has a subnormal sine or cosine, so
    // the bound above holds for the public function unchanged.
    void operator()(double x, double& s, double& c) const noexcept;
};
inline constexpr sincos_t sincos{};

// sin and cos as single functions: the s and c of sincos above, with its
// contracts and bits (fronts that call it; both are computed).
struct sin_t final {
    [[nodiscard]] float operator()(float angle) const noexcept;
    [[nodiscard]] double operator()(double x) const noexcept;
};
inline constexpr sin_t sin{};
struct cos_t final {
    [[nodiscard]] float operator()(float angle) const noexcept;
    [[nodiscard]] double operator()(double x) const noexcept;
};
inline constexpr cos_t cos{};

// e^x for a float, correctly rounded for every float (exhaustively checked,
// 4,278,190,080 finite floats), overflow to infinity included; a correctly
// rounded result below 2^-126 (x below about -87.336) returns +0, and a
// subnormal x gives 1. NaN returns NaN, -infinity returns +0. Owns every
// input.
struct exp_t final {
    [[nodiscard]] float operator()(float x) const noexcept;

    // e^x for a double, within 0.500001 ulp (100 million inputs measured; about
    // 1 in 6 million results is not the correctly rounded double). Owns every
    // input: above ln(DBL_MAX) it returns +infinity; a result below 2^-1022 (x
    // below about ln(2^-1022) = -708.396) returns +0, and a subnormal x gives
    // 1; NaN returns NaN and -infinity returns +0.
    [[nodiscard]] double operator()(double x) const noexcept;
};
inline constexpr exp_t exp{};

// Natural, binary and decimal logarithms. Float, region kernel: correctly
// rounded for every positive normal float, proved: a double-double within
// 2^-62 rounded once, every positive normal float screened against that
// bound (tools/math/region_exhaustive.py, a replica of the kernel's
// operations, deciding the close cases against a 400-bit reference); the
// compiled kernel's agreement is checked on every float pattern by
// tests/math_region_tests.cpp --exhaustive. Float, today's kernel (the
// default): a cheap path, kept only where its error bound (2^-40 relative,
// 2^-39 for log2 and log10; argued by hand in log_core.hpp, not
// machine-checked) makes the rounding certain, and
// otherwise the region kernel's result. Until R3 that fallback rounded the
// double result to float, a second rounding: log was wrong at five
// floats and log10, modelled, at one; the exhaustive check of the corrected function (2,139,095,039
// floats each, tests/math_tests.cpp --exhaustive) has not yet run.
// Double: within 0.500012 ulp (240 million inputs measured per function;
// about 1 in 24 million results is not the correctly rounded double).
// Own every input: +0 and -0 give -infinity, negative x and -infinity give
// NaN, +infinity gives +infinity, NaN gives NaN; a subnormal x is read as
// zero of its sign and so gives -infinity, a negative one included. No
// result is subnormal. log(1) = +0, log2(2^k) = k and log10(10^n) = n (for the exactly
// representable powers) are exact, and so is log10(1 / 10^n) = -n for the same n.
struct log_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr log_t log{};
struct log2_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr log2_t log2{};
struct log10_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr log10_t log10{};

// x^y. Owns every input, following C99 Annex F: pow(x, +-0) = 1 and
// pow(1, y) = 1 even for NaN; negative x is defined for integer y only (NaN
// otherwise) and takes the sign of the integer's parity; zero and infinite
// x and infinite y give the Annex F zeros and infinities. Exactly
// representable results (2^n, 3^2, 10^n for n <= 22, x^1, ...) are exact.
// Double, today's kernel (the default; the reciprocal grid since
// 2026-11-22): within 0.51 ulp for normal results, by an exact rational
// budget of every rounding (0.509424 ulp, tools/math/
// pow_grid_certificate.py; the model's correspondence with the code is
// argued, not machine checked); measured 0.501712 ulp at worst over 2.45
// million pairs, the same bits at every SIMD level. Double, region kernel:
// within 0.500097 ulp for normal results, proved (tools/math/
// region_certificate.py, exact rational accounting of every rounding). A result below the smallest normal returns zero of
// its sign (stx_auxlib's kernel rounded those on the subnormal grid, 1 ulp
// off on 6 of 20 million); a subnormal x is read as zero of its sign (the
// Annex F zero cases then apply: pow(subnormal, -1) = +infinity), and a
// subnormal y as zero (pow(x, subnormal) = 1). Float, today's kernel (the
// default): a cheap double kernel certified for rounding, else the double
// result (within 0.51 ulp) rounded once, then flushed. By that analysis
// (argued, not machine checked): correctly rounded at every pair whose x^y
// is not within 2^-52.7 (relative) of a float midpoint, at every exact
// result and exact midpoint, and at every pair with integer y in [1, 40]
// (an exact sweep of x^n near midpoints, tools/math/pow_float_midpoints.py).
// Not proved: the other pairs within 2^-52.7 of a midpoint; correct at
// every sampled pair. Float, region kernel (round, test, decide): proved
// (tools/math/region_certificate.py, tools/math/
// pow_float_accurate_certificate.py, exact rational arithmetic) correctly
// rounded at every pair whose x^y is not within 2^-94 of a float midpoint,
// at every exact result and exact midpoint (detected exactly), and at every
// integer y in [1, 40]. Not proved: a pair within 2^-94 of a midpoint
// without being one; none is known (no published complete list of binary32
// pow's hard cases exists to check against).
struct pow_t final {
    [[nodiscard]] double operator()(double x, double y) const noexcept;
    [[nodiscard]] float operator()(float x, float y) const noexcept;
};
inline constexpr pow_t pow{};

// sqrt(x^2 + y^2) without intermediate overflow or underflow. Owns every
// input: an infinite operand gives +infinity even when the other is NaN
// (Annex F), otherwise NaN gives NaN; hypot(x, +-0) = |x|. Subnormal
// operands are read as zero: hypot of two subnormals is +0. Accuracy: see
// tests/math_tests.cpp. Float, today's kernel (the default): correctly
// rounded at every sampled pair (100,000,000; sampled, not proved). Region
// kernel: correctly rounded for every pair, by construction (the exact
// a^2 + b^2, its square root rounded, and the rounding decided exactly
// against the midpoint); 2.1 times slower than today's in the R2 bench,
// with the same results at every tested pair.
struct hypot_t final {
    [[nodiscard]] double operator()(double x, double y) const noexcept;
    [[nodiscard]] float operator()(float x, float y) const noexcept;
};
inline constexpr hypot_t hypot{};

// Inverse trigonometric functions. Own every input, following C99 Annex F:
// atan(+-infinity) = +-pi/2; atan2's zeros, infinities and signs as Annex F
// lists them (atan2(+-0, -0) = +-pi, atan2(+-0, +0) = +-0, ...); asin and
// acos are NaN outside [-1, 1]; acos(1) = +0; signs of zero are kept.
// Subnormal arguments are read as zero of their sign (atan and asin give
// that zero, acos gives pi/2, atan2 follows its zero cases), and a result
// that would be subnormal (atan2 of a tiny y over a huge x) is zero of its
// sign. Accuracy: see tests/math_tests.cpp.
struct atan_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr atan_t atan{};
struct atan2_t final {
    [[nodiscard]] double operator()(double y, double x) const noexcept;
    [[nodiscard]] float operator()(float y, float x) const noexcept;
};
inline constexpr atan2_t atan2{};
struct asin_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr asin_t asin{};
struct acos_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr acos_t acos{};

// tan x for |x| <= 2^32 (refused above, as for sincos). Below 2^-27
// tan x = x (sign of zero kept); a subnormal x gives zero of its sign.
// Double: within 0.51 ulp for every double 2^-27 <= |x| <= 2^32 on both
// paths, proved as for sincos (today's kernel measured worst 0.500154 ulp
// over the sampled regions; the region kernel, the default, not yet
// measured). Float: correctly rounded, checked exhaustively
// against the test reference for |x| <= 2^20, sampled above.
struct tan_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr tan_t tan{};

// Cube root. Owns every input: zeros, infinities and NaN are their own cube
// roots; exact cubes (8, 27, 2^(3k), ...) give exact roots. A subnormal x
// is read as zero of its sign and gives that zero (its exact cube root
// would be normal: 2^-1074 has root 2^-358).
struct cbrt_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr cbrt_t cbrt{};

// Hyperbolic functions and their inverses. Own every input: sinh and cosh
// overflow to infinity, tanh saturates at +-1, acosh(1) = +0, atanh(+-1) =
// +-infinity, NaN outside acosh's [1, inf) and atanh's [-1, 1], signs of
// zero kept. A subnormal x is read as zero of its sign: sinh, tanh, asinh
// and atanh give that zero, cosh gives 1, acosh gives NaN. Accuracy: see
// tests/math_tests.cpp.
struct sinh_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr sinh_t sinh{};
struct cosh_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr cosh_t cosh{};
struct tanh_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr tanh_t tanh{};
struct asinh_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr asinh_t asinh{};
struct acosh_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr acosh_t acosh{};
struct atanh_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr atanh_t atanh{};

// 2^x. Float: correctly rounded for every float (proved: the core's bound,
// tools/math/r1_certificate.py, and an exhaustive screen of every float on
// the fast path, tests/math_completion_tests.cpp --exhaustive). Double:
// within 0.5000001 ulp, proved (the certificate: 2^-79.9 relative before the one rounding). 2^n is exact for every
// integer n with a normal result. Owns every input: +infinity above the
// range, +0 for -infinity and for results below the smallest normal (the
// subnormal rule), NaN for NaN; a subnormal x gives 1.
struct exp2_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr exp2_t exp2{};

// e^x - 1, accurate for x near 0. Float: correctly rounded for every float
// (proved as exp2's). Double: within 0.5012 ulp, proved (2^-62.8 relative before the one rounding, in the series region below 2^-5). Owns every
// input: expm1(+-0) = +-0, -1 for x below -38 and for -infinity, +infinity
// above ln(DBL_MAX) (ln(FLT_MAX) for float), NaN for NaN; a subnormal x is
// read as zero of its sign and gives that zero.
struct expm1_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr expm1_t expm1{};

// log(1 + x), accurate for x near 0. Float: correctly rounded for every
// float (proved as exp2's). Double: within 0.5000001 ulp, proved (2^-75.8 relative). Owns
// every input: log1p(+-0) = +-0, log1p(-1) = -infinity, NaN below -1 and for
// NaN, +infinity for +infinity; a subnormal x is read as zero of its sign
// and gives that zero. No result is subnormal.
struct log1p_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr log1p_t log1p{};

// Half-turn sine and cosine: sin(pi x) and cos(pi x), for every finite x.
// The reduction to the nearest multiple of 1/128 is exact, so no multiple of
// pi is subtracted and large arguments lose nothing (at and above 2^53 every
// double is an even whole number: sine 0, cosine 1). Exact at whole and half
// numbers: the sine's zeros take x's sign (sinpi(-3) = -0), cospi of a half
// number is +0, and +-1 are exact. Infinities and NaN give NaN (NaN payloads
// kept). Double: measured within 0.50002 ulp (sinpi) and 0.50012 ulp (cospi)
// over 172,288 inputs against MPFR, for this kernel's operations in this
// order (the study, 2026-11-18); the exact head is proved
// (tools/math/half_turn_certificate.py and compile-time checks), the
// rounding of the low parts is not. A subnormal x is read as zero of its
// sign: sine that zero, cosine 1; no normal x has a subnormal result. Float:
// the double result of the widened argument, rounded once.
struct sincospi_t final {
    void operator()(float x, float& s, float& c) const noexcept;
    void operator()(double x, double& s, double& c) const noexcept;
};
inline constexpr sincospi_t sincospi{};
struct sinpi_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr sinpi_t sinpi{};
struct cospi_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr cospi_t cospi{};

// Normalized sinc, sin(pi x) / (pi x): even, 1 at zero (and below 2^-28 in
// magnitude), +0 at every nonzero whole number and at both infinities; NaN
// gives NaN. Double: measured within 0.5003 ulp (as sinpi). A subnormal x
// gives 1. Float: the double result rounded once. There is no radian sinc
// (owner, 2026-11-22): sin(x) / x is sincpi(x / pi). The quotient rounds
// twice (pi to double, then the division), a relative error up to about
// 2^-52 in the argument, so the phase error grows with |x| and the result
// loses accuracy near the zeros and at large |x|; sincpi itself is exact
// in the half-turn argument it is given.
struct sincpi_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr sincpi_t sincpi{};

// cos(x) - 1 in radians without cancellation, as -2 sin^2(x/2), for
// |x| <= 2^32 (sin's limit); larger |x|, infinities and NaN give NaN.
// cosm1(+-0) = -0. Double: measured within 0.5001 ulp (as sinpi). A result
// below the smallest normal (|x| below about 2^-511) returns -0, and a
// subnormal x gives -0. Float: the double result rounded once, then
// flushed.
struct cosm1_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr cosm1_t cosm1{};

// cos(pi x) - 1 without cancellation, as -2 sin^2(pi x / 2), for every
// finite x: -0 at even whole numbers (zero included), -2 exactly at odd
// ones; infinities and NaN give NaN. Double: measured within 0.5015 ulp (as
// sinpi). Results below the smallest normal return -0, as for cosm1. Float:
// the double result rounded once, then flushed.
struct cosm1pi_t final {
    [[nodiscard]] double operator()(double x) const noexcept;
    [[nodiscard]] float operator()(float x) const noexcept;
};
inline constexpr cosm1pi_t cosm1pi{};

// Sine and cosine of an angle in degrees, for every finite x (2026-11-22,
// for GUI.Forms' rotations, arcs and gradient directions). The reduction
// to the nearest multiple of 90 degrees is exact for every finite double,
// so every multiple of 90 is exact: 0, 90, 180 and 270 give (0, 1), (1, 0),
// (0, -1) and (-1, 0), and large arguments lose nothing. Every zero result
// is +0, whatever the sign of x (sincosd(-180) gives (+0, -1)), so a quarter
// turn's rotation has the same bits however it was reached; otherwise the
// sine is odd and the cosine even. Infinities and NaN give NaN (NaN
// payloads kept). Double: the rest of at most 46 degrees becomes half-turns
// rest/180 as a double-double (its low part exact to 2^-106) and takes the
// half-turn kernel of sincospi, so the accuracy is sincospi's (measured
// within 0.5002 ulp, above) plus at most 2^-100 relative from the
// conversion; tests/math_completion_tests.cpp samples it against a
// double-double reference with the half-turn limit, 0.5005 ulp (not yet
// measured on this kernel; not proved). A subnormal x is read as zero:
// (+0, 1). A sine that would be subnormal (|x| below about 2^-1016
// degrees) is +0. Float: the double result of the widened argument,
// rounded once, flushed, and a zero written as +0.
struct sincosd_t final {
    void operator()(double x, double& s, double& c) const noexcept;
    void operator()(float x, float& s, float& c) const noexcept;
};
inline constexpr sincosd_t sincosd{};

} // namespace stxlib::math
