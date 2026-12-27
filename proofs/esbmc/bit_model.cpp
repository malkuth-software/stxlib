// ESBMC harness: proofs/esbmc/model/bit, the loop-free <bit> the other
// harnesses include, against the C++20 definitions bit by bit ([bit.count],
// [bit.pow.two]), over every 64-bit argument and for each width STXlib's
// allocator uses (u64 and u32).
//
// Run (ESBMC 8.6, from the repository root):
//   esbmc proofs/esbmc/bit_model.cpp --std c++20 -I proofs/esbmc/model \
//     --function harness_bit_model --unwind 65
// The definitions below are loops over the 64 bit positions, constant
// bounds that --unwind 65 unrolls completely, with ESBMC's unwinding
// assertions on (--unwind 64 fails one). Broken variant:
// -DBROKEN_BIT_MODEL compares against a countl_zero off by one at 0.

#include <bit>

extern "C" unsigned long long __VERIFIER_nondet_ulonglong(void);
extern "C" void __ESBMC_assert(bool, const char*);

namespace {

// [bit.count]: the consecutive 0 bits from the most significant one.
int defined_countl_zero(const unsigned long long value, const int digits) {
    int count = 0;
    bool seen = false;
    for (int position = 63; position >= 0; --position) {
        if (position >= digits) continue;
        if (((value >> position) & 1ULL) != 0) seen = true;
        if (!seen) count = count + 1;
    }
    return count;
}

// The consecutive 0 bits from the least significant one.
int defined_countr_zero(const unsigned long long value, const int digits) {
    int count = 0;
    bool seen = false;
    for (int position = 0; position < 64; ++position) {
        if (position >= digits) continue;
        if (((value >> position) & 1ULL) != 0) seen = true;
        if (!seen) count = count + 1;
    }
    return count;
}

int defined_popcount(const unsigned long long value) {
    int count = 0;
    for (int position = 0; position < 64; ++position) count = count + static_cast<int>((value >> position) & 1ULL);
    return count;
}

} // namespace

void harness_bit_model() {
    const unsigned long long wide = __VERIFIER_nondet_ulonglong();
    const unsigned narrow = static_cast<unsigned>(wide);
    int expected_left = defined_countl_zero(wide, 64);
#if defined(BROKEN_BIT_MODEL)
    if (wide == 0) expected_left = 63;
#endif
    __ESBMC_assert(std::countl_zero(wide) == expected_left, "countl_zero, 64 bits");
    __ESBMC_assert(std::countl_zero(narrow) == defined_countl_zero(narrow, 32), "countl_zero, 32 bits");
    __ESBMC_assert(std::countr_zero(wide) == defined_countr_zero(wide, 64), "countr_zero, 64 bits");
    __ESBMC_assert(std::countr_zero(narrow) == defined_countr_zero(narrow, 32), "countr_zero, 32 bits");
    __ESBMC_assert(std::popcount(wide) == defined_popcount(wide), "popcount, 64 bits");
    __ESBMC_assert(std::popcount(narrow) == defined_popcount(narrow), "popcount, 32 bits");
    __ESBMC_assert(std::bit_width(wide) == 64 - defined_countl_zero(wide, 64), "bit_width, 64 bits");
    __ESBMC_assert(std::bit_width(narrow) == 32 - defined_countl_zero(narrow, 32), "bit_width, 32 bits");
    __ESBMC_assert(std::has_single_bit(wide) == (defined_popcount(wide) == 1), "has_single_bit, 64 bits");
    __ESBMC_assert(std::has_single_bit(narrow) == (defined_popcount(narrow) == 1), "has_single_bit, 32 bits");
}
