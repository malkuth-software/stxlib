// ESBMC harness: the owned vocabulary's growth policy
// (include/stxlib/detail/growth.hpp) over 64-bit operands, bit-precise.
// Command (ESBMC 8.6, from the repository root):
//
//   esbmc proofs/esbmc/vocabulary_growth.cpp --std c++20 -I proofs/esbmc/model \
//     -I include -I src -I $(clang -print-resource-dir)/include \
//     --function harness_grown_capacity --unwind 62
//
// The doubling loop starts at 16 or more and doubles a value that stays
// below 2^64, so it runs at most 60 times; --unwind 62 is complete and
// --unwind 61 fails the loop's unwinding assertion. -DBROKEN_CLAIM adds a
// false claim (growth gives exactly what is wanted), which fails. Also run
// with --32 -D__wasm32__ (32-bit usize).
// ESBMC 8.6's unwinding assertions are on by default (8.6 has no
// --unwinding-assertions option and refuses it; only
// --no-unwinding-assertions turns them off, and no run here passes it), so
// a bound too small fails the run rather than passing it.
// proofs/esbmc/model/bit is the loop-free <bit> (proofs/esbmc/
// stx_minmallocpp.cpp says why); Clang's resource include gives ESBMC the
// stdarg.h it lacks on macOS. Results: proofs/REPORT.md. The 8-bit
// version of the same properties is checked by exhaustion in
// tests/owned_vocabulary_tests.cpp (growth_policy_exhaustive_8bit).

#include "stxlib/detail/growth.hpp"

extern "C" unsigned long __VERIFIER_nondet_ulong(void);
extern "C" void __ESBMC_assume(bool);
extern "C" void __ESBMC_assert(bool, const char*);

using stxlib::usize;

void harness_grown_capacity() {
    const usize current = __VERIFIER_nondet_ulong();
    const usize wanted = __VERIFIER_nondet_ulong();
    const usize element_size = __VERIFIER_nondet_ulong();
    __ESBMC_assume(element_size > 0);
    const usize maximum = stxlib::usize_max / element_size;
    __ESBMC_assume(current <= maximum);
    const usize result = stxlib::detail::grown_capacity<usize>(current, wanted, element_size);
    if (wanted > maximum) {
        __ESBMC_assert(result == 0, "an unrepresentable request yields 0");
        return;
    }
    __ESBMC_assert(result >= wanted, "the result holds what is wanted");
    __ESBMC_assert(result >= current, "the result never shrinks");
    __ESBMC_assert(result <= maximum, "the result's byte size is representable");
    if (wanted <= current) __ESBMC_assert(result == current, "no growth when there is room");
#if defined(BROKEN_CLAIM)
    // False: growth doubles, so a request past the capacity gets more.
    if (wanted > current) __ESBMC_assert(result == wanted, "growth gives exactly what is wanted");
#endif
}
