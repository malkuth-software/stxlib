// The autovectorized form: no intrinsic, the same text on every target.
// The build has contraction off, so a product and the add or subtract that
// takes it stay two roundings, as with the intrinsics; the high lane's sign
// flip is the same bit operation as SSE2's xor. Loads and stores go through
// __builtin_memcpy, which leaves any alignment to the target's unaligned
// vector access.
using V2 = double __attribute__((vector_size(16)));
using V2Bits = u64 __attribute__((vector_size(16)));
using V4F = float __attribute__((vector_size(16)));

inline V2 v2_ld(const double* p) noexcept {
    check_lane_extent(p, 2 * sizeof(*p));
    V2 a{};
    __builtin_memcpy(&a, p, sizeof(a));
    return a;
}
inline void v2_st(double* p, V2 a) noexcept { check_lane_extent(p, 2 * sizeof(*p)); __builtin_memcpy(p, &a, sizeof(a)); }
inline V2 v2_add(V2 a, V2 b) noexcept { return a + b; }
inline V2 v2_sub(V2 a, V2 b) noexcept { return a - b; }
inline V2 v2_mul(V2 a, V2 b) noexcept { return a * b; }
inline V2 v2_set1(double x) noexcept { return V2{x, x}; }
inline V2 v2_setlh(double l, double h) noexcept { return V2{l, h}; }
inline V2 v2_unplo(V2 a, V2 b) noexcept { return __builtin_shufflevector(a, b, 0, 2); }
inline V2 v2_unphi(V2 a, V2 b) noexcept { return __builtin_shufflevector(a, b, 1, 3); }
inline V2 v2_dup0(V2 a) noexcept { return __builtin_shufflevector(a, a, 0, 0); }
inline V2 v2_dup1(V2 a) noexcept { return __builtin_shufflevector(a, a, 1, 1); }
inline V2 v2_neghi(V2 a) noexcept {
    return std::bit_cast<V2>(std::bit_cast<V2Bits>(a) ^ V2Bits{0, 0x8000000000000000ULL});
}
inline V2 v2_swap(V2 a) noexcept { return __builtin_shufflevector(a, a, 1, 0); }
inline double v2_lane0(V2 a) noexcept { return a[0]; }
inline double v2_lane1(V2 a) noexcept { return a[1]; }

inline V4F v4f_ld(const float* p) noexcept {
    check_lane_extent(p, 4 * sizeof(*p));
    V4F a{};
    __builtin_memcpy(&a, p, sizeof(a));
    return a;
}
inline void v4f_st(float* p, V4F a) noexcept { check_lane_extent(p, 4 * sizeof(*p)); __builtin_memcpy(p, &a, sizeof(a)); }
inline V4F v4f_add(V4F a, V4F b) noexcept { return a + b; }
inline V4F v4f_sub(V4F a, V4F b) noexcept { return a - b; }
inline V4F v4f_mul(V4F a, V4F b) noexcept { return a * b; }
inline V4F v4f_set1(float x) noexcept { return V4F{x, x, x, x}; }
inline V4F v4f_set4(float a, float b, float c, float d) noexcept { return V4F{a, b, c, d}; }
inline V4F v4f_catlo(V4F a, V4F b) noexcept { return __builtin_shufflevector(a, b, 0, 1, 4, 5); }
inline V4F v4f_cathi(V4F a, V4F b) noexcept { return __builtin_shufflevector(a, b, 2, 3, 6, 7); }
inline V4F v4f_ziplo(V4F a, V4F b) noexcept { return __builtin_shufflevector(a, b, 0, 4, 1, 5); }
inline V4F v4f_ziphi(V4F a, V4F b) noexcept { return __builtin_shufflevector(a, b, 2, 6, 3, 7); }
inline V4F v4f_swap_pairs(V4F a) noexcept { return __builtin_shufflevector(a, a, 1, 0, 3, 2); }
inline V4F v4f_swap_halves(V4F a) noexcept { return __builtin_shufflevector(a, a, 2, 3, 0, 1); }
