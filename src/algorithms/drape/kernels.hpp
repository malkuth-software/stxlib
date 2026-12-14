#pragma once

// stxlib::drape's kernel table: the two repeated kernels of one relaxation sweep
// (include/stxlib/drape.hpp), compiled once per SIMD tier through variant.inc
// (kernels_scalar.cpp, kernels_v128.cpp, kernels_avx2_fma.cpp) and chosen once per call from
// simd::selected_level(). Every tier gives the scalar tier's bits: the operations are IEEE
// binary32 add, subtract and multiply in the order written, the projection is a
// compare-select, and no fused multiply-add appears.
//
//   curvature_row  the sheet's curvature (the five-point Laplacian over 16) along one row of
//                  the band, from the lookahead;
//   descend_row    one projected Nesterov step along one row of the box: the bending force
//                  (the Laplacian of the curvature), the step from the lookahead, the
//                  projection onto the obstacle, and the new lookahead.
//
// Pointers address a row's first node; a row's neighbours above and below are `stride` values
// away. Inputs and outputs never overlap (relax.cpp establishes it before the sweeps).

#include "stxlib/simd.hpp"
#include "stxlib/types.hpp"

namespace stxlib::drape::detail {

// The step's coefficients, fixed for a call (relax.cpp derives them from the plate).
struct Step final {
    float tension{0.0f};
    float bending{0.0f};
    float spring{0.0f};
    // 1 / L.
    float inverse{0.0f};
    // (sqrt(L) - sqrt(spring)) / (sqrt(L) + sqrt(spring)).
    float momentum{0.0f};
};

// One row of the box for descend_row: `count` nodes from each pointer. The curvature is read at
// each node and its four neighbours (curvature_stride apart), every other field at the node.
struct DescendRow final {
    const float* curvature{nullptr};
    usize curvature_stride{0};
    const float* obstacle{nullptr};
    const float* load{nullptr};
    float* height{nullptr};
    float* lookahead{nullptr};
    usize count{0};
};

struct Kernels final {
    // curvature[i] = ((((s[i-1] + s[i+1]) + s[i-stride]) + s[i+stride]) - 4 s[i]) / 16 for i in
    // [0, count), s = sheet.
    void (*curvature_row)(const float* sheet, usize stride, usize count, float* curvature);
    // For each node: next = max(obstacle, y + inverse ((tension c - bending d) + spring (load -
    // y))), y the lookahead, c the curvature, d its own five-point Laplacian over 16; lookahead =
    // next + momentum (next - height); height = next. Both stored values are flushed.
    void (*descend_row)(const DescendRow& row, const Step& step);
};

namespace scalar {
const Kernels& kernels() noexcept;
}
namespace v128 {
const Kernels& kernels() noexcept;
}
namespace avx2_fma {
const Kernels& kernels() noexcept;
}

// The table for a level, falling back to the highest tier this build compiled.
[[nodiscard]] const Kernels& kernels_for(simd::Level level) noexcept;

} // namespace stxlib::drape::detail
