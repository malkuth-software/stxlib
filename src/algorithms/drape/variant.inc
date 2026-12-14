// One SIMD tier of stxlib::drape's kernels. kernels_scalar.cpp, kernels_v128.cpp and
// kernels_avx2_fma.cpp define STXLIB_DRAPE_LEVEL (0 scalar, 1 SSE2, NEON or SIMD128, 2 AVX2) and
// STXLIB_DRAPE_VARIANT (the namespace), then include this file, which compiles the kernels for
// that tier into stxlib::drape::detail::STXLIB_DRAPE_VARIANT and defines its table.
//
// The avx2_fma tier is compiled for that target through an attribute pushed after the last
// #include and popped at the end (stxlib::conv's variant.inc): no standard or STXlib header is
// inside it, so no shared inline code carries AVX instructions into a lower tier.
//
// Each kernel is one template over its lane group, run on the tier's Lanes across the row and
// on ScalarLanes for the row's last count mod width nodes, with the same operations in the same
// order, so a node's bits do not depend on its place in the row or on the tier. The kernels
// decide nothing per node: the projection and the flush are selects.

#if !defined(STXLIB_DRAPE_LEVEL) || !defined(STXLIB_DRAPE_VARIANT)
#error "variant.inc needs STXLIB_DRAPE_LEVEL and STXLIB_DRAPE_VARIANT"
#endif

#include "kernels.hpp"

#include "core/subnormal.hpp"
#include "stxlib/types.hpp"

#include <cstddef>
#include <cstdint>

#if STXLIB_DRAPE_LEVEL >= 1
#if defined(__x86_64__) || defined(_M_X64)
#define STXLIB_DRAPE_X86 1
#include <emmintrin.h>
#if STXLIB_DRAPE_LEVEL >= 2
#include <immintrin.h>
#endif
#elif defined(__aarch64__) || defined(_M_ARM64)
#define STXLIB_DRAPE_NEON 1
#include <arm_neon.h>
#elif defined(__wasm_simd128__)
// WebAssembly SIMD128: f32x4 arithmetic is IEEE 754 correctly rounded, with no fused
// multiply-add, so the lanes agree with the scalar tier bit for bit as NEON's and SSE2's do.
#define STXLIB_DRAPE_WASM 1
#include <wasm_simd128.h>
#else
#error "STXLIB_DRAPE_LEVEL >= 1 needs x86-64, arm64 or wasm SIMD128"
#endif
#endif

#if STXLIB_DRAPE_LEVEL >= 2 && defined(__clang__)
#define STXLIB_DRAPE_TARGET_PUSH _Pragma("clang attribute push(__attribute__((target(\"avx2,fma\"))), apply_to = function)")
#define STXLIB_DRAPE_TARGET_POP _Pragma("clang attribute pop")
#else
#define STXLIB_DRAPE_TARGET_PUSH
#define STXLIB_DRAPE_TARGET_POP
#endif

#if defined(__GNUC__) || defined(__clang__)
#define STXLIB_DRAPE_INLINE inline __attribute__((always_inline))
#define STXLIB_DRAPE_RESTRICT __restrict__
#else
#define STXLIB_DRAPE_INLINE __forceinline
#define STXLIB_DRAPE_RESTRICT __restrict
#endif

STXLIB_DRAPE_TARGET_PUSH

namespace stxlib::drape::detail::STXLIB_DRAPE_VARIANT {

namespace {

#include "lanes.inc"

// The curvature at nodes [i, i + Group::width) of a row.
template <typename Group>
STXLIB_DRAPE_INLINE void curvature_at(const float* const STXLIB_DRAPE_RESTRICT sheet, const std::size_t stride,
                                      const std::size_t i, float* const STXLIB_DRAPE_RESTRICT curvature) noexcept {
    const typename Group::Value centre = Group::load(sheet + i);
    const typename Group::Value west = Group::load(sheet + i - 1);
    const typename Group::Value east = Group::load(sheet + i + 1);
    const typename Group::Value north = Group::load(sheet + i - stride);
    const typename Group::Value south = Group::load(sheet + i + stride);
    const typename Group::Value around = Group::add(Group::add(Group::add(west, east), north), south);
    const typename Group::Value laplacian = Group::sub(around, Group::mul(Group::set(4.0f), centre));
    Group::store(curvature + i, Group::mul(laplacian, Group::set(0.0625f)));
}

void curvature_row(const float* const sheet, const usize stride, const usize count, float* const curvature) {
    const std::size_t whole = count - count % Lanes::width;
    for (std::size_t i = 0; i < whole; i += Lanes::width) curvature_at<Lanes>(sheet, stride, i, curvature);
    for (std::size_t i = whole; i < count; ++i) curvature_at<ScalarLanes>(sheet, stride, i, curvature);
}

// The coefficients of a Step as lane groups, set once per row.
template <typename Group>
struct StepLanes final {
    typename Group::Value tension;
    typename Group::Value bending;
    typename Group::Value spring;
    typename Group::Value inverse;
    typename Group::Value momentum;
    typename Group::Value four;
    typename Group::Value sixteenth;
};

template <typename Group>
STXLIB_DRAPE_INLINE StepLanes<Group> step_lanes(const Step& step) noexcept {
    const StepLanes<Group> result{Group::set(step.tension), Group::set(step.bending), Group::set(step.spring),
                                  Group::set(step.inverse), Group::set(step.momentum), Group::set(4.0f),
                                  Group::set(0.0625f)};
    return result;
}

// One projected Nesterov step at nodes [i, i + Group::width) of a row (kernels.hpp).
template <typename Group>
STXLIB_DRAPE_INLINE void descend_at(const float* const STXLIB_DRAPE_RESTRICT curvature, const std::size_t stride,
                                    const float* const STXLIB_DRAPE_RESTRICT obstacle,
                                    const float* const STXLIB_DRAPE_RESTRICT loads, float* const STXLIB_DRAPE_RESTRICT height,
                                    float* const STXLIB_DRAPE_RESTRICT lookahead, const StepLanes<Group>& c,
                                    const std::size_t i) noexcept {
    const typename Group::Value bend = Group::load(curvature + i);
    const typename Group::Value west = Group::load(curvature + i - 1);
    const typename Group::Value east = Group::load(curvature + i + 1);
    const typename Group::Value north = Group::load(curvature + i - stride);
    const typename Group::Value south = Group::load(curvature + i + stride);
    const typename Group::Value around = Group::add(Group::add(Group::add(west, east), north), south);
    const typename Group::Value bend_laplacian = Group::mul(Group::sub(around, Group::mul(c.four, bend)), c.sixteenth);
    const typename Group::Value y = Group::load(lookahead + i);
    const typename Group::Value pull = Group::mul(c.spring, Group::sub(Group::load(loads + i), y));
    const typename Group::Value force =
        Group::add(Group::sub(Group::mul(c.tension, bend), Group::mul(c.bending, bend_laplacian)), pull);
    const typename Group::Value stepped = Group::add(y, Group::mul(c.inverse, force));
    const typename Group::Value next = Group::flush(Group::upper(Group::load(obstacle + i), stepped));
    const typename Group::Value moved = Group::sub(next, Group::load(height + i));
    const typename Group::Value ahead = Group::flush(Group::add(next, Group::mul(c.momentum, moved)));
    Group::store(lookahead + i, ahead);
    Group::store(height + i, next);
}

void descend_row(const DescendRow& row, const Step& step) {
    const StepLanes<Lanes> wide = step_lanes<Lanes>(step);
    const StepLanes<ScalarLanes> narrow = step_lanes<ScalarLanes>(step);
    const std::size_t whole = row.count - row.count % Lanes::width;
    for (std::size_t i = 0; i < whole; i += Lanes::width) {
        descend_at<Lanes>(row.curvature, row.curvature_stride, row.obstacle, row.load, row.height, row.lookahead, wide, i);
    }
    for (std::size_t i = whole; i < row.count; ++i) {
        descend_at<ScalarLanes>(row.curvature, row.curvature_stride, row.obstacle, row.load, row.height, row.lookahead,
                                narrow, i);
    }
}

} // namespace

const Kernels& kernels() noexcept {
    static constexpr Kernels table{curvature_row, descend_row};
    return table;
}

} // namespace stxlib::drape::detail::STXLIB_DRAPE_VARIANT

STXLIB_DRAPE_TARGET_POP

#undef STXLIB_DRAPE_TARGET_PUSH
#undef STXLIB_DRAPE_TARGET_POP
