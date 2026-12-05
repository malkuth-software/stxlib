/* 128-bit integer division for x86_64- and aarch64-pc-windows-msvc (README.md beside
   this file): __divti3, __modti3, __udivti3 and __umodti3, the compiler-rt
   names clang calls for a 128-bit / or % it does not inline. The own
   runtime has no compiler-rt (the toolchain's is MinGW's), and a division
   of two run-time __int128 values asks for these: stx_btree's ExactCost
   and the platform tests' Wide (lld-link: __divti3 undefined, Windows run
   2026-12-03).

   The calling convention is the compiler's own: clang lowers the libcall
   and compiles these definitions for the same target with the same rules
   (on x64, 128-bit arguments passed by reference and the result in xmm0;
   on arm64, register pairs x0:x1 and x2:x3 and the result in x0:x1), so
   the C definitions match the calls the compiler emits on each target. Nothing here
   divides two 128-bit values with / or %, which would call these again:
   the work is 64-bit division and 128-bit shifts, compares and subtracts,
   which clang inlines on x86_64 and aarch64.

   Division by zero traps, as the hardware's 64-bit division faults. */

typedef unsigned __int128 stxlib_u128;
typedef __int128 stxlib_i128;
typedef unsigned long long stxlib_u64_builtin;

/* Leading zero bits of a nonzero value. */
static int stxlib_leading_zeros_128(const stxlib_u128 value)
{
    const stxlib_u64_builtin high = (stxlib_u64_builtin)(value >> 64);
    if (high != 0) return __builtin_clzll(high);
    return 64 + __builtin_clzll((stxlib_u64_builtin)value);
}

/* The quotient of dividend by divisor, and the remainder in *remainder. */
static stxlib_u128 stxlib_divide_128(const stxlib_u128 dividend, const stxlib_u128 divisor,
                                     stxlib_u128 *const remainder)
{
    if (divisor == 0) __builtin_trap();
    if ((dividend >> 64) == 0 && (divisor >> 64) == 0) {
        const stxlib_u64_builtin narrow_dividend = (stxlib_u64_builtin)dividend;
        const stxlib_u64_builtin narrow_divisor = (stxlib_u64_builtin)divisor;
        *remainder = narrow_dividend % narrow_divisor;
        return narrow_dividend / narrow_divisor;
    }
    if (divisor > dividend) {
        *remainder = dividend;
        return 0;
    }
    /* Shift and subtract, from the divisor's top bit set under the
       dividend's: one quotient bit per step, at most 128 steps. */
    const int shift = stxlib_leading_zeros_128(divisor) - stxlib_leading_zeros_128(dividend);
    stxlib_u128 step = divisor << shift;
    stxlib_u128 quotient = 0;
    stxlib_u128 rest = dividend;
    for (int bit = 0; bit <= shift; ++bit) {
        quotient <<= 1;
        if (rest >= step) {
            rest -= step;
            quotient |= 1;
        }
        step >>= 1;
    }
    *remainder = rest;
    return quotient;
}

/* The magnitude of a signed value, wrapping for the most negative. */
static stxlib_u128 stxlib_magnitude_128(const stxlib_i128 value)
{
    const stxlib_u128 bits = (stxlib_u128)value;
    return value < 0 ? (stxlib_u128)0 - bits : bits;
}

stxlib_u128 __udivti3(const stxlib_u128 dividend, const stxlib_u128 divisor)
{
    stxlib_u128 remainder = 0;
    return stxlib_divide_128(dividend, divisor, &remainder);
}

stxlib_u128 __umodti3(const stxlib_u128 dividend, const stxlib_u128 divisor)
{
    stxlib_u128 remainder = 0;
    (void)stxlib_divide_128(dividend, divisor, &remainder);
    return remainder;
}

/* Truncating, as C's /: the quotient is negative when the signs differ. */
stxlib_i128 __divti3(const stxlib_i128 dividend, const stxlib_i128 divisor)
{
    stxlib_u128 remainder = 0;
    const stxlib_u128 quotient =
        stxlib_divide_128(stxlib_magnitude_128(dividend), stxlib_magnitude_128(divisor), &remainder);
    const int negative = (dividend < 0) != (divisor < 0);
    return (stxlib_i128)(negative ? (stxlib_u128)0 - quotient : quotient);
}

/* As C's %: the remainder takes the dividend's sign. */
stxlib_i128 __modti3(const stxlib_i128 dividend, const stxlib_i128 divisor)
{
    stxlib_u128 remainder = 0;
    (void)stxlib_divide_128(stxlib_magnitude_128(dividend), stxlib_magnitude_128(divisor), &remainder);
    return (stxlib_i128)(dividend < 0 ? (stxlib_u128)0 - remainder : remainder);
}
