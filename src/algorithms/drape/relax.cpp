// stxlib::drape::relax (include/stxlib/drape.hpp): validation, the step's coefficients, the
// workspace, and the sweeps over the kernels of kernels.hpp.
//
// Every fact the kernels rely on is established here, before the first sweep: the lattice's
// extent, the views' counts, no overlap between the sheet and anything else, the plate's
// domain, finite values over every node a sweep reads, and no subnormal among them (the sheet's
// are flushed in place; the ground's, read-only, are copied flushed into the workspace for the
// box when any is subnormal). The sweeps then decide nothing per node.
//
// Regions, for a box g clipped to the interior:
//   g       the nodes a sweep writes (height and lookahead) and reads (obstacle, load, height);
//   band    g grown by one, clipped to the interior: where a sweep computes the curvature;
//   reach   band grown by one (inside the lattice, since band is inside the interior): where a
//           sweep reads the lookahead.
// The curvature buffer covers g grown by one, row-major with stride width(g) + 2. Its entries
// outside the band (on the lattice's outermost nodes) are zero and never written, so the bending
// force there sees a curvature of zero, as the lattice's held edge.

#include "relax.hpp"

#include "core/subnormal.hpp"
#include "stxlib/casts.hpp"
#include "stxlib/error.hpp"
#include "stxlib/simd.hpp"
#include "stxlib/text_view.hpp"

#include <cmath>
#include <cstdint>
#include <limits>

namespace stxlib::drape {

namespace {

OperationStatus refused(const TextView message) noexcept {
    const OperationStatus result = OperationStatus::failure(
        ErrorRecord::make(ErrorKind::invalid_argument, "stxlib.drape.relax", ErrorDetail{.message = message}));
    return result;
}

[[nodiscard]] bool empty(const Box& box) noexcept {
    const bool result = box.left >= box.right || box.top >= box.bottom;
    return result;
}

[[nodiscard]] usize lesser(const usize a, const usize b) noexcept { return b < a ? b : a; }
[[nodiscard]] usize greater(const usize a, const usize b) noexcept { return a < b ? b : a; }

// The addresses a view's values occupy, [first, end), for the overlap test.
struct Extent final {
    std::uintptr_t first{0};
    std::uintptr_t end{0};
};

[[nodiscard]] Extent extent_of(const float* const values, const usize count) noexcept {
    const std::uintptr_t first = stxlib::address_value(values);
    const Extent result{first, first + count * sizeof(float)};
    return result;
}

[[nodiscard]] bool overlap(const Extent& a, const Extent& b) noexcept {
    const bool result = a.first < b.end && b.first < a.end;
    return result;
}

[[nodiscard]] bool finite_over(const float* const field, const usize columns, const Box& box) noexcept {
    for (usize j = box.top; j < box.bottom; ++j) {
        for (usize i = box.left; i < box.right; ++i) {
            if (!std::isfinite(field[j * columns + i])) return false;
        }
    }
    return true;
}

[[nodiscard]] bool subnormal_over(const float* const field, const usize columns, const Box& box) noexcept {
    std::uint32_t any = 0;
    for (usize j = box.top; j < box.bottom; ++j) {
        for (usize i = box.left; i < box.right; ++i) any = any | stxlib::detail::subnormal_bit(field[j * columns + i]);
    }
    const bool result = any != 0;
    return result;
}

// Writes only the subnormal values, so a call stores nothing outside its box unless it read a
// subnormal there (drape.hpp, threads).
void flush_over(float* const field, const usize columns, const Box& box) noexcept {
    for (usize j = box.top; j < box.bottom; ++j) {
        for (usize i = box.left; i < box.right; ++i) {
            const usize k = j * columns + i;
            if (stxlib::detail::subnormal_bit(field[k]) != 0) field[k] = stxlib::detail::flush_subnormal(field[k]);
        }
    }
}

// The box's values, flushed, row-major with stride width(box).
void copy_flushed(const float* const field, const usize columns, const Box& box, float* const out) noexcept {
    const usize width = box.right - box.left;
    for (usize j = box.top; j < box.bottom; ++j) {
        for (usize i = box.left; i < box.right; ++i) {
            out[(j - box.top) * width + (i - box.left)] = stxlib::detail::flush_subnormal(field[j * columns + i]);
        }
    }
}

[[nodiscard]] bool plate_valid(const Plate& plate) noexcept {
    const float smallest_normal = std::numeric_limits<float>::min();
    if (!std::isfinite(plate.bending) || !std::isfinite(plate.tension) || !std::isfinite(plate.spring)) return false;
    const bool result = plate.bending >= 0.0f && plate.tension >= 0.0f && plate.spring >= smallest_normal;
    return result;
}

// The step for a valid plate (drape.hpp): L = spring + tension / 2 + bending / 4, summed left to
// right; the step 1 / L; the momentum (sqrt(L) - sqrt(spring)) / (sqrt(L) + sqrt(spring)).
// sqrt is correctly rounded (A1, rule 2).
[[nodiscard]] detail::Step step_for(const Plate& plate) noexcept {
    const float bound = plate.spring + 0.5f * plate.tension + 0.25f * plate.bending;
    const float root = std::sqrt(bound);
    const float root_spring = std::sqrt(plate.spring);
    detail::Step result;
    result.tension = plate.tension;
    result.bending = plate.bending;
    result.spring = plate.spring;
    result.inverse = 1.0f / bound;
    result.momentum = (root - root_spring) / (root + root_spring);
    return result;
}

// A field's rows over the box: the first row's pointer at the box's left column, and the stride.
struct Rows final {
    const float* first{nullptr};
    usize stride{0};
};

} // namespace

namespace detail {

OperationStatus relax_with(const Kernels& kernels, const Lattice& lattice, const Box& box, const usize sweeps,
                           const Plate& plate, const Ground& ground, const Sheet& sheet, Workspace& workspace) noexcept {
    const usize columns = lattice.columns;
    const usize rows = lattice.rows;
    if (columns < 3 || rows < 3) return refused("the lattice is smaller than 3 x 3 nodes");
    if (columns > usize_max / rows || columns * rows > usize_max / sizeof(float)) {
        return refused("the lattice's node count is not representable");
    }
    const usize count = columns * rows;
    if (ground.obstacle.count() != count || ground.load.count() != count || sheet.height.count() != count ||
        sheet.lookahead.count() != count) {
        return refused("a view does not hold columns x rows values");
    }
    const Extent height_extent = extent_of(sheet.height.data(), count);
    const Extent lookahead_extent = extent_of(sheet.lookahead.data(), count);
    const Extent obstacle_extent = extent_of(ground.obstacle.data(), count);
    const Extent load_extent = extent_of(ground.load.data(), count);
    if (overlap(height_extent, lookahead_extent) || overlap(height_extent, obstacle_extent) ||
        overlap(height_extent, load_extent) || overlap(lookahead_extent, obstacle_extent) ||
        overlap(lookahead_extent, load_extent)) {
        return refused("the sheet overlaps itself or the ground");
    }
    if (!plate_valid(plate)) return refused("the plate's coefficients are outside their domain");
    const Step step = step_for(plate);
    if (!std::isfinite(step.inverse) || step.inverse < std::numeric_limits<float>::min()) {
        return refused("the plate's bound L is too large: 1 / L is subnormal");
    }

    const Box g{greater(box.left, 1), greater(box.top, 1), lesser(box.right, columns - 1), lesser(box.bottom, rows - 1)};
    if (empty(g)) return OperationStatus::success();
    const Box band{greater(g.left - 1, 1), greater(g.top - 1, 1), lesser(g.right + 1, columns - 1),
                   lesser(g.bottom + 1, rows - 1)};
    const Box reach{band.left - 1, band.top - 1, band.right + 1, band.bottom + 1};
    float* const height = sheet.height.data();
    float* const lookahead = sheet.lookahead.data();
    const float* const obstacle = ground.obstacle.data();
    const float* const load = ground.load.data();
    if (!finite_over(obstacle, columns, g) || !finite_over(load, columns, g) || !finite_over(height, columns, g) ||
        !finite_over(lookahead, columns, reach)) {
        return refused("a value the call reads is not finite");
    }
    if (sweeps == 0) return OperationStatus::success();

    // The workspace: every allocation before the first write to the sheet.
    const usize width = g.right - g.left;
    const usize box_rows = g.bottom - g.top;
    const usize curvature_stride = width + 2;
    const usize curvature_count = curvature_stride * (box_rows + 2);
    Vector<float>& curvature = WorkspaceAccess::curvature(workspace);
    if (curvature.count() < curvature_count) {
        const OperationStatus grown = curvature.resize(curvature_count);
        if (grown.failed()) return grown;
    }
    const bool obstacle_copied = subnormal_over(obstacle, columns, g);
    const bool load_copied = subnormal_over(load, columns, g);
    Vector<float>& obstacle_copy = WorkspaceAccess::obstacle(workspace);
    Vector<float>& load_copy = WorkspaceAccess::load(workspace);
    if (obstacle_copied && obstacle_copy.count() < width * box_rows) {
        const OperationStatus grown = obstacle_copy.resize(width * box_rows);
        if (grown.failed()) return grown;
    }
    if (load_copied && load_copy.count() < width * box_rows) {
        const OperationStatus grown = load_copy.resize(width * box_rows);
        if (grown.failed()) return grown;
    }

    Rows obstacle_rows{obstacle + g.top * columns + g.left, columns};
    if (obstacle_copied) {
        copy_flushed(obstacle, columns, g, obstacle_copy.begin());
        obstacle_rows = Rows{obstacle_copy.begin(), width};
    }
    Rows load_rows{load + g.top * columns + g.left, columns};
    if (load_copied) {
        copy_flushed(load, columns, g, load_copy.begin());
        load_rows = Rows{load_copy.begin(), width};
    }
    flush_over(height, columns, g);
    flush_over(lookahead, columns, reach);
    float* const bend = curvature.begin();
    for (usize k = 0; k < curvature_count; ++k) bend[k] = 0.0f;

    // Curvature row r covers lattice row g.top - 1 + r, from column g.left - 1.
    for (usize n = 0; n < sweeps; ++n) {
        for (usize j = band.top; j < band.bottom; ++j) {
            float* const target = bend + (j - (g.top - 1)) * curvature_stride + (band.left - (g.left - 1));
            kernels.curvature_row(lookahead + j * columns + band.left, columns, band.right - band.left, target);
        }
        for (usize j = g.top; j < g.bottom; ++j) {
            DescendRow row;
            row.curvature = bend + (j - (g.top - 1)) * curvature_stride + 1;
            row.curvature_stride = curvature_stride;
            row.obstacle = obstacle_rows.first + (j - g.top) * obstacle_rows.stride;
            row.load = load_rows.first + (j - g.top) * load_rows.stride;
            row.height = height + j * columns + g.left;
            row.lookahead = lookahead + j * columns + g.left;
            row.count = width;
            kernels.descend_row(row, step);
        }
    }
    return OperationStatus::success();
}

} // namespace detail

OperationStatus relax_t::operator()(const Lattice& lattice, const Box& box, const usize sweeps, const Plate& plate,
                                    const Ground& ground, const Sheet& sheet, Workspace& workspace) const noexcept {
    const detail::Kernels& kernels = detail::kernels_for(simd::selected_level());
    const OperationStatus result = detail::relax_with(kernels, lattice, box, sweeps, plate, ground, sheet, workspace);
    return result;
}

} // namespace stxlib::drape
