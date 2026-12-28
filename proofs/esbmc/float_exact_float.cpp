// ESBMC harness: the float error-free transformations of
// src/core/float_exact.hpp, bit-precise (SMT floating-point theory).
// Command (ESBMC 8.6, from the repository root):
//
//   esbmc proofs/esbmc/float_exact_float.cpp --std c++20 -I proofs/esbmc/model \
//     -I include -I src -I $(clang -print-resource-dir)/include \
//     --floatbv --function <harness>
//
// No loop is reached from these harnesses (float_exact.hpp's loops are in
// the expansion functions, which none calls), so no bound is given and
// nothing is cut. -DBROKEN_CLAIM gives each harness a false claim or drops
// fast_two_sum's precondition, and must fail.
// ESBMC 8.6's unwinding assertions are on by default (8.6 has no
// --unwinding-assertions option and refuses it; only
// --no-unwinding-assertions turns them off, and no run here passes it), so
// a bound too small fails the run rather than passing it.
// proofs/esbmc/model/bit is the loop-free <bit> (proofs/esbmc/
// stx_minmallocpp.cpp says why); Clang's resource include gives ESBMC the
// stdarg.h it lacks on macOS. Results: proofs/REPORT.md.
//
// for each harness below. Each assumes the primitive's range as
// float_exact.hpp's predicates state it (since claude/float-exact-edges:
// sum operands at most 2^126 in magnitude, which implies a finite sum, so
// the sum harnesses assert it instead of assuming it; products with both operands in split's
// range, a zero included, and exponent(a) + exponent(b) <= 125, which
// exclude the M5 counterexamples) (and, for the
// sum, an exponent gap of at most 28, so the check in double is exact) and
// asserts exactness checked in double, where every value involved is
// exactly representable: a float sum within that gap, a float product (48
// significant bits), and the pair value + error.
//
// Pointer width: run each harness twice, as above (64-bit) and with
// `--32 -D__wasm32__` added (wasm32's 32-bit usize and uptr; types.hpp
// admits 32-bit pointers only under __wasm32__, and the cores here have no
// other __wasm32__ branch). ESBMC's --32 and -D options are as its --help
// lists them; ESBMC 8.6 takes both.

#include "core/float_exact.hpp"

extern "C" float __VERIFIER_nondet_float(void);
extern "C" void __ESBMC_assume(bool);
extern "C" void __ESBMC_assert(bool, const char*);

namespace fe = stxlib::float_exact;

void harness_two_sum() {
    const float a = __VERIFIER_nondet_float();
    const float b = __VERIFIER_nondet_float();
    __ESBMC_assume(fe::in_sum_range(a) && fe::in_sum_range(b));
    __ESBMC_assume(a == 0.0f || b == 0.0f ||
                   (fe::exponent_of(a) - fe::exponent_of(b) <= 28 && fe::exponent_of(b) - fe::exponent_of(a) <= 28));
    const fe::Pair<float> sum = fe::raw::two_sum(a, b);
    __ESBMC_assert(fe::finite(sum.value), "the sum is finite over the range");
    __ESBMC_assert(static_cast<double>(sum.value) + static_cast<double>(sum.error) ==
                       static_cast<double>(a) + static_cast<double>(b),
                   "two_sum is exact");
    __ESBMC_assert(fe::zero_or_normal(sum.error), "two_sum's error is zero or normal");
#if defined(BROKEN_CLAIM)
    __ESBMC_assert(sum.error == 0.0f, "false: every sum is exact in float");
#endif
}

void harness_fast_two_sum() {
    const float a = __VERIFIER_nondet_float();
    const float b = __VERIFIER_nondet_float();
    __ESBMC_assume(fe::in_sum_range(a) && fe::in_sum_range(b));
#if !defined(BROKEN_CLAIM)
    // The broken variant drops fast_two_sum's precondition.
    __ESBMC_assume(a == 0.0f || b == 0.0f || fe::exponent_of(a) >= fe::exponent_of(b));
#endif
    const fe::Pair<float> fast = fe::raw::fast_two_sum(a, b);
    const fe::Pair<float> sum = fe::raw::two_sum(a, b);
    __ESBMC_assert(fe::finite(sum.value), "the sum is finite over the range");
    __ESBMC_assert(fast.value == sum.value && fast.error == sum.error, "fast_two_sum equals two_sum");
}

void harness_two_product() {
    const float a = __VERIFIER_nondet_float();
    const float b = __VERIFIER_nondet_float();
    __ESBMC_assume(fe::in_product_range(a, b));
    const fe::Pair<float> dekker = fe::raw::two_product_dekker(a, b);
    __ESBMC_assume(fe::finite(dekker.value));
    const double exact = static_cast<double>(a) * static_cast<double>(b);
    __ESBMC_assert(static_cast<double>(dekker.value) + static_cast<double>(dekker.error) == exact,
                   "Dekker's product is exact");
    __ESBMC_assert(fe::zero_or_normal(dekker.error), "the product's error is zero or normal");
#if defined(BROKEN_CLAIM)
    __ESBMC_assert(dekker.error == 0.0f, "false: every product is exact in float");
#endif
    const fe::Pair<float> fused = fe::raw::two_product_fused(a, b);
    __ESBMC_assert(fused.value == dekker.value && fused.error == dekker.error, "the two forms agree");
}

void harness_split() {
    const float a = __VERIFIER_nondet_float();
    __ESBMC_assume(fe::in_split_range(a));
    const fe::Pair<float> parts = fe::raw::split(a);
    __ESBMC_assert(static_cast<double>(parts.value) + static_cast<double>(parts.error) == static_cast<double>(a),
                   "the split is exact");
#if defined(BROKEN_CLAIM)
    __ESBMC_assert(parts.error == 0.0f, "false: every float fits 12 bits");
#endif
}
