// stxlib::conv::Surface (include/stxlib/conv.hpp): line layouts and cell shapes, and the
// tensor surface with its derivatives. The cell kernel is surface_kernel.hpp.
//
// Restated from stx_conv's src/surface.cpp (STX 7d6eef6) with the same arithmetic in the same
// order. What differs is what STXlib requires (docs/CODE_STYLE_APPENDIX.md, A1; house style
// section 2): the constructor's exceptions become make's results, std::vector becomes Vector,
// and std::floor, std::isfinite and std::fabs become the exact restatements below, which give
// the same values (floor keeps the argument itself when it is already whole, so its zero keeps
// its sign as std::floor's does).

#include "surface_kernel.hpp"

#include "stxlib/conv.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/vector.hpp"

#include <array>
#include <new>

namespace stxlib::conv::detail {

// A surface: its shape, whether it is compiled, the admitted u-cells of every row
// ([(row cells_u + cell) channels + channel]), the shape of every cell, and whether each
// v-cell reads the row three below / four above its first node (only the four-sample end
// stencils do).
struct SurfaceState final {
    SurfaceShape shape{};
    bool ready{false};
    Vector<surface::Cell<double>> rows;
    Vector<surface::CellShape> shapes_u;
    Vector<surface::CellShape> shapes_v;
    Vector<u8> reads_low;
    Vector<u8> reads_high;
};

namespace surface {

namespace {

// A walk to the segment's ends stops after this many nodes: pick_jet only tells distances
// below two apart and spans below five, so a capped distance gives the same jet.
constexpr i64 walk_limit = 5;

// 2^52: from here on every binary64 is whole.
constexpr double whole_from = 4503599627370496.0;

bool finite(const double x) noexcept { return x == x && x - x == 0.0; }

double magnitude(const double x) noexcept { return x < 0.0 ? -x : x; }

// std::floor, exactly: a whole (or non-finite) argument is returned as it is, zero's sign
// included; otherwise truncation, one lower below zero.
double floor_of(const double x) noexcept {
    if (!(x > -whole_from && x < whole_from)) return x;
    const double truncated = static_cast<double>(static_cast<i64>(x));
    if (truncated == x) return x;
    return truncated > x ? truncated - 1.0 : truncated;
}

usize wrapped_index(const i64 node, const usize nodes) noexcept {
    const i64 count = static_cast<i64>(nodes);
    const i64 remainder = node % count;
    const i64 wrapped = remainder < 0 ? remainder + count : remainder;
    return static_cast<usize>(wrapped);
}

bool is_seam(const LineLayout& layout, const i64 node) noexcept {
    const i64 last = static_cast<i64>(layout.nodes) - 1;
    if (!layout.periodic && (node <= 0 || node >= last)) return true;
    if (layout.seams.count() == 0) return false;
    const bool seam = layout.seams[wrapped_index(node, layout.nodes)] != 0U;
    return seam;
}

bool has_any_seam(const LineLayout& layout) noexcept {
    if (!layout.periodic) return true;
    for (usize index = 0; index < layout.seams.count(); ++index) {
        if (layout.seams[index] != 0U) return true;
    }
    return false;
}

// The jet of a node `before` nodes after the start and `after` nodes before the end of its
// segment.
Jet pick_jet(const i64 before, const i64 after, const SurfaceClosure closure) noexcept {
    if (before >= 2 && after >= 2) return Jet::interior;
    const i64 span = before + after;
    if (closure == SurfaceClosure::paper && span >= 4) {
        if (before == 0) return Jet::paper_first;
        if (after == 0) return Jet::paper_last;
        return Jet::paper_central;
    }
    if (span >= 3) {
        if (before == 0) return Jet::first4;
        if (after == 0) return Jet::last4;
        if (before == 1) return Jet::second4;
        return Jet::penultimate4;
    }
    if (span == 2) {
        if (before == 0) return Jet::first3;
        if (after == 0) return Jet::last3;
        return Jet::central3;
    }
    const Jet secant = before == 0 ? Jet::first2 : Jet::last2;
    return secant;
}

// The jet of `node` as the cell [cell, cell + 1] sees it.
Jet jet_in_cell(const LineLayout& layout, const bool any_seam, const i64 cell, const i64 node) noexcept {
    if (!any_seam) return Jet::interior;
    i64 start = cell;
    while (!is_seam(layout, start) && cell - start < walk_limit) --start;
    i64 end = cell + 1;
    while (!is_seam(layout, end) && end - (cell + 1) < walk_limit) ++end;
    const Jet jet = pick_jet(node - start, end - node, layout.closure);
    return jet;
}

CellShape shape_of(const LineLayout& layout, const bool any_seam, const usize cell) noexcept {
    CellShape shape;
    const i64 i = static_cast<i64>(cell);
    shape.has_previous = layout.periodic || cell > 0U;
    shape.has_next = layout.periodic || cell + 2U < layout.nodes;
    shape.left = jet_in_cell(layout, any_seam, i, i);
    shape.right = jet_in_cell(layout, any_seam, i, i + 1);
    shape.previous = shape.has_previous ? jet_in_cell(layout, any_seam, i - 1, i) : shape.left;
    shape.next = shape.has_next ? jet_in_cell(layout, any_seam, i + 1, i + 1) : shape.right;
    // Six samples y[i-2 .. i+3] inside one segment.
    shape.six = !is_seam(layout, i) && !is_seam(layout, i - 1) && !is_seam(layout, i + 1) && !is_seam(layout, i + 2);
    const bool near_open_end = !layout.periodic && (cell < 2U || cell + 3U >= layout.nodes);
    if (near_open_end) shape.six = false;
    return shape;
}

// Only the four-sample end stencils reach three nodes before or four after a cell's first
// node.
bool reaches_low(const Jet jet) noexcept { return jet == Jet::last4 || jet == Jet::paper_last; }
bool reaches_high(const Jet jet) noexcept { return jet == Jet::first4 || jet == Jet::paper_first; }

// a b, or false when it overflows.
bool product_fits(const usize a, const usize b, usize& product) noexcept {
    if (a != 0U && b > static_cast<usize>(-1) / a) return false;
    product = a * b;
    return true;
}

bool shape_valid(const SurfaceShape& shape) noexcept {
    const usize minimum_u = shape.periodic_u ? 3U : 2U;
    const bool channels_fit = shape.channels >= 1U && shape.channels <= max_surface_channels;
    const bool known = (shape.closure == SurfaceClosure::paper || shape.closure == SurfaceClosure::cubic) &&
                       (shape.bubble == SurfaceBubble::none || shape.bubble == SurfaceBubble::standard ||
                        shape.bubble == SurfaceBubble::continuous);
    const bool valid = shape.nodes_u >= minimum_u && shape.nodes_v >= 2U && channels_fit && known;
    return valid;
}

usize cells_along(const usize nodes, const bool periodic) noexcept {
    const usize cells = periodic ? nodes : nodes - 1U;
    return cells;
}

// The cell and local parameter in [0, 1] of a coordinate.
void locate(const double x, const usize cells, const bool periodic, usize& cell, double& t) noexcept {
    const double extent = static_cast<double>(cells);
    double position = x;
    if (periodic) {
        // Past 2^52 cells the quotient rounds, and the product may round above the position,
        // so the remainder can fall on either side of [0, extent).
        position = position - floor_of(position / extent) * extent;
        if (!(position >= 0.0)) position = 0.0;
        if (position >= extent) position = 0.0;
    } else {
        position = position < 0.0 ? 0.0 : position > extent ? extent : position;
    }
    double whole = floor_of(position);
    if (whole >= extent) whole = extent - 1.0;
    cell = static_cast<usize>(whole);
    t = position - whole;
}

struct Location final {
    usize cell = 0;
    double t = 0.0;
};

usize cells_u_of(const SurfaceState& state) noexcept { return cells_along(state.shape.nodes_u, state.shape.periodic_u); }
usize cells_v_of(const SurfaceState& state) noexcept { return state.shape.nodes_v - 1U; }

Location locate_u(const SurfaceState& state, const double u) noexcept {
    Location location;
    locate(u, cells_u_of(state), state.shape.periodic_u, location.cell, location.t);
    return location;
}

Location locate_v(const SurfaceState& state, const double v) noexcept {
    Location location;
    locate(v, cells_v_of(state), false, location.cell, location.t);
    return location;
}

OperationStatus refused(const ErrorKind kind, const Operation operation, const TextView message) noexcept {
    return OperationStatus::failure(ErrorRecord::make(kind, operation, ErrorDetail{.message = message}));
}

} // namespace

} // namespace surface

} // namespace stxlib::conv::detail

namespace stxlib::conv {

using detail::SurfaceState;
namespace kernel = detail::surface;

Surface::~Surface() { release(); }

Surface::Surface(Surface&& other) noexcept : state_(other.state_) { other.state_ = nullptr; }

Surface& Surface::operator=(Surface&& other) noexcept {
    if (this != &other) {
        release();
        state_ = other.state_;
        other.state_ = nullptr;
    }
    return *this;
}

void Surface::release() noexcept {
    SurfaceState* const state = state_;
    state_ = nullptr;
    if (state == nullptr) return;
    (*state).~SurfaceState();
    memory::release(state);
}

OperationResult<Surface> Surface::make(const SurfaceShape& shape) noexcept {
    constexpr Operation operation = "stxlib.conv.surface.make";
    if (!kernel::shape_valid(shape)) {
        return OperationResult<Surface>::failure(ErrorRecord::make(
            ErrorKind::invalid_argument, operation,
            ErrorDetail{.message = "a surface needs 2 nodes along v and along an open u, 3 around a periodic u, "
                                   "and 1 to max_surface_channels channels"}));
    }
    const usize cells_u_count = kernel::cells_along(shape.nodes_u, shape.periodic_u);
    const usize cells_v_count = shape.nodes_v - 1U;
    usize row_cells = 0;
    usize node_values = 0;
    usize nodes = 0;
    // The node count itself must be representable for compile's check.
    const bool fits = kernel::product_fits(shape.nodes_v, cells_u_count, row_cells) &&
                      kernel::product_fits(row_cells, shape.channels, row_cells) &&
                      kernel::product_fits(shape.nodes_u, shape.nodes_v, nodes) &&
                      kernel::product_fits(nodes, shape.channels, node_values);
    if (!fits) {
        return OperationResult<Surface>::failure(
            ErrorRecord::make(ErrorKind::limit_exceeded, operation, ErrorDetail{.message = "the surface's size overflows"}));
    }
    const ErrorRecord exhausted = ErrorRecord::make(ErrorKind::out_of_memory, operation);
    void* const block = memory::allocate(sizeof(SurfaceState), alignof(SurfaceState));
    if (block == nullptr) return OperationResult<Surface>::failure(exhausted);
    SurfaceState* const state = ::new (block) SurfaceState();
    Surface surface(state);
    (*state).shape = shape;
    OperationStatus status = (*state).rows.resize(row_cells);
    if (status.succeeded()) status = (*state).shapes_u.resize(cells_u_count);
    if (status.succeeded()) status = (*state).shapes_v.resize(cells_v_count);
    if (status.succeeded()) status = (*state).reads_low.resize(cells_v_count);
    if (status.succeeded()) status = (*state).reads_high.resize(cells_v_count);
    if (status.failed()) return OperationResult<Surface>::failure(exhausted);
    return OperationResult<Surface>::success(static_cast<Surface&&>(surface));
}

bool Surface::ready() const noexcept { return state_ != nullptr && (*state_).ready; }

SurfaceShape Surface::shape() const noexcept {
    if (state_ == nullptr) {
        SurfaceShape empty{};
        empty.channels = 0;
        return empty;
    }
    return (*state_).shape;
}

usize Surface::cells_u() const noexcept { return state_ == nullptr ? 0 : kernel::cells_u_of(*state_); }

usize Surface::cells_v() const noexcept { return state_ == nullptr ? 0 : kernel::cells_v_of(*state_); }

usize Surface::storage_bytes() const noexcept {
    if (state_ == nullptr) return 0;
    const SurfaceState& state = *state_;
    const usize bytes = sizeof(SurfaceState) + state.rows.capacity() * sizeof(kernel::Cell<double>) +
                        (state.shapes_u.capacity() + state.shapes_v.capacity()) * sizeof(kernel::CellShape) +
                        state.reads_low.capacity() + state.reads_high.capacity();
    return bytes;
}

OperationStatus Surface::compile(const View<double> nodes, const View<u8> seams_u, const View<u8> seams_v) noexcept {
    constexpr Operation operation = "stxlib.conv.surface.compile";
    // Validation first: nothing is written until the whole input is known good.
    if (state_ == nullptr) return kernel::refused(ErrorKind::invalid_argument, operation, "empty surface");
    SurfaceState& state = *state_;
    const usize channels = state.shape.channels;
    const usize expected = state.shape.nodes_u * state.shape.nodes_v * channels;
    if (nodes.count() != expected) {
        return kernel::refused(ErrorKind::invalid_argument, operation, "the nodes are not nodes_u nodes_v channels values");
    }
    if ((seams_u.count() != 0 && seams_u.count() != state.shape.nodes_u) ||
        (seams_v.count() != 0 && seams_v.count() != state.shape.nodes_v)) {
        return kernel::refused(ErrorKind::invalid_argument, operation, "a seam table is neither empty nor one entry per node");
    }
    for (usize index = 0; index < nodes.count(); ++index) {
        if (!kernel::finite(nodes[index])) return kernel::refused(ErrorKind::invalid_argument, operation, "a node is not finite");
    }
    for (usize index = 0; index < nodes.count(); ++index) {
        if (kernel::magnitude(nodes[index]) > max_surface_magnitude) {
            return kernel::refused(ErrorKind::out_of_range, operation, "a node's magnitude is over max_surface_magnitude");
        }
    }

    kernel::LineLayout layout_u;
    layout_u.nodes = state.shape.nodes_u;
    layout_u.periodic = state.shape.periodic_u;
    layout_u.closure = state.shape.closure;
    layout_u.seams = seams_u;
    kernel::LineLayout layout_v;
    layout_v.nodes = state.shape.nodes_v;
    layout_v.periodic = false;
    layout_v.closure = state.shape.closure;
    layout_v.seams = seams_v;
    const bool any_seam_u = kernel::has_any_seam(layout_u);
    const bool any_seam_v = kernel::has_any_seam(layout_v);
    const usize count_u = kernel::cells_u_of(state);
    const usize count_v = kernel::cells_v_of(state);
    kernel::CellShape* const shapes_u = state.shapes_u.mutable_view().data();
    kernel::CellShape* const shapes_v = state.shapes_v.mutable_view().data();
    u8* const reads_low = state.reads_low.mutable_view().data();
    u8* const reads_high = state.reads_high.mutable_view().data();
    for (usize cell = 0U; cell < count_u; ++cell) shapes_u[cell] = kernel::shape_of(layout_u, any_seam_u, cell);
    for (usize cell = 0U; cell < count_v; ++cell) {
        const kernel::CellShape form = kernel::shape_of(layout_v, any_seam_v, cell);
        shapes_v[cell] = form;
        const bool low = kernel::reaches_low(form.left) || kernel::reaches_low(form.previous) || kernel::reaches_low(form.right);
        const bool high = kernel::reaches_high(form.right) || kernel::reaches_high(form.next) || kernel::reaches_high(form.left);
        reads_low[cell] = static_cast<u8>(low ? 1U : 0U);
        reads_high[cell] = static_cast<u8>(high ? 1U : 0U);
    }

    // The u-cells of every row, channel by channel, from an eight-node window (wrapped around a
    // periodic u; outside an open u the entries are zero and never read).
    const i64 node_count_u = static_cast<i64>(state.shape.nodes_u);
    kernel::Cell<double>* const rows = state.rows.mutable_view().data();
    std::array<double, 8> window{};
    for (usize row = 0U; row < state.shape.nodes_v; ++row) {
        const usize row_start = row * state.shape.nodes_u;
        for (usize cell = 0U; cell < count_u; ++cell) {
            for (usize channel = 0U; channel < channels; ++channel) {
                for (usize k = 0U; k < 8U; ++k) {
                    const i64 index = static_cast<i64>(cell) - 3 + static_cast<i64>(k);
                    window[k] = 0.0;
                    if (state.shape.periodic_u) {
                        const usize wrapped = kernel::wrapped_index(index, state.shape.nodes_u);
                        window[k] = nodes[(row_start + wrapped) * channels + channel];
                    } else if (index >= 0 && index < node_count_u) {
                        window[k] = nodes[(row_start + static_cast<usize>(index)) * channels + channel];
                    }
                }
                rows[(row * count_u + cell) * channels + channel] =
                    kernel::compile_cell<double>(window, shapes_u[cell], state.shape.bubble);
            }
        }
    }
    state.ready = true;
    return OperationStatus::success();
}

OperationStatus Surface::evaluate(const double u, const double v, const MutableView<double> values) const noexcept {
    constexpr Operation operation = "stxlib.conv.surface.evaluate";
    if (state_ == nullptr || !(*state_).ready) {
        return kernel::refused(ErrorKind::invalid_argument, operation, "the surface is not compiled");
    }
    if (!kernel::finite(u) || !kernel::finite(v)) {
        return kernel::refused(ErrorKind::out_of_range, operation, "a coordinate is not finite");
    }
    const SurfaceState& state = *state_;
    const usize channels = state.shape.channels;
    if (values.count() < channels) return kernel::refused(ErrorKind::invalid_argument, operation, "the output is short");
    const kernel::Location at_u = kernel::locate_u(state, u);
    const kernel::Location at_v = kernel::locate_v(state, v);
    const kernel::Basis<double> basis_u = kernel::make_basis(at_u.t);
    const kernel::Basis<double> basis_v = kernel::make_basis(at_v.t);
    const usize count_u = kernel::cells_u_of(state);
    const i64 node_count_v = static_cast<i64>(state.shape.nodes_v);
    const kernel::Cell<double>* const rows = state.rows.view().data();
    const u8* const reads_low = state.reads_low.view().data();
    const u8* const reads_high = state.reads_high.view().data();
    // The u-line values at u of the eight rows around the v-cell, per channel.
    std::array<std::array<double, 8>, max_surface_channels> windows{};
    for (usize k = 0U; k < 8U; ++k) {
        const i64 row = static_cast<i64>(at_v.cell) - 3 + static_cast<i64>(k);
        const bool skipped = row < 0 || row >= node_count_v || (k == 0U && reads_low[at_v.cell] == 0U) ||
                             (k == 7U && reads_high[at_v.cell] == 0U);
        if (skipped) continue;
        const usize first = (static_cast<usize>(row) * count_u + at_u.cell) * channels;
        for (usize channel = 0U; channel < channels; ++channel) {
            windows[channel][k] = kernel::evaluate_cell(rows[first + channel], basis_u);
        }
    }
    const kernel::CellShape& across_shape = state.shapes_v.view().data()[at_v.cell];
    for (usize channel = 0U; channel < channels; ++channel) {
        const kernel::Cell<double> across = kernel::compile_cell<double>(windows[channel], across_shape, state.shape.bubble);
        values[channel] = kernel::evaluate_cell(across, basis_v);
    }
    return OperationStatus::success();
}

OperationStatus Surface::evaluate_with_derivatives(const double u, const double v, SurfaceSample& sample) const noexcept {
    constexpr Operation operation = "stxlib.conv.surface.evaluate_with_derivatives";
    if (state_ == nullptr || !(*state_).ready) {
        return kernel::refused(ErrorKind::invalid_argument, operation, "the surface is not compiled");
    }
    if (!kernel::finite(u) || !kernel::finite(v)) {
        return kernel::refused(ErrorKind::out_of_range, operation, "a coordinate is not finite");
    }
    const SurfaceState& state = *state_;
    const usize channels = state.shape.channels;
    const kernel::Location at_u = kernel::locate_u(state, u);
    const kernel::Location at_v = kernel::locate_v(state, v);
    // The rows' values at u carry their derivative along u; the v-cell is admitted from those,
    // so its currents carry it too. The derivative along v comes from the basis alone.
    const kernel::Basis<kernel::Dual1> basis_u = kernel::make_basis(kernel::Dual1(at_u.t, 1.0));
    const kernel::Basis<kernel::Dual1> basis_v = kernel::make_basis(kernel::Dual1(at_v.t, 1.0));
    const usize count_u = kernel::cells_u_of(state);
    const i64 node_count_v = static_cast<i64>(state.shape.nodes_v);
    const kernel::Cell<double>* const rows = state.rows.view().data();
    const u8* const reads_low = state.reads_low.view().data();
    const u8* const reads_high = state.reads_high.view().data();
    std::array<std::array<kernel::Dual1, 8>, max_surface_channels> windows{};
    for (usize k = 0U; k < 8U; ++k) {
        const i64 row = static_cast<i64>(at_v.cell) - 3 + static_cast<i64>(k);
        const bool skipped = row < 0 || row >= node_count_v || (k == 0U && reads_low[at_v.cell] == 0U) ||
                             (k == 7U && reads_high[at_v.cell] == 0U);
        if (skipped) continue;
        const usize first = (static_cast<usize>(row) * count_u + at_u.cell) * channels;
        for (usize channel = 0U; channel < channels; ++channel) {
            windows[channel][k] = kernel::evaluate_cell(rows[first + channel], basis_u);
        }
    }
    const kernel::CellShape& across_shape = state.shapes_v.view().data()[at_v.cell];
    for (usize channel = 0U; channel < channels; ++channel) {
        const kernel::Cell<kernel::Dual1> across =
            kernel::compile_cell<kernel::Dual1>(windows[channel], across_shape, state.shape.bubble);
        double value = across.anchor.value;
        double along = across.anchor.derivative;
        double crossing = 0.0;
        for (usize j = 0U; j < 5U; ++j) {
            value = value + across.currents[j].value * basis_v.tau[j].value;
            along = along + across.currents[j].derivative * basis_v.tau[j].value;
            crossing = crossing + across.currents[j].value * basis_v.tau[j].derivative;
        }
        sample.value[channel] = value + across.bubble.value * basis_v.psi.value;
        sample.along_u[channel] = along + across.bubble.derivative * basis_v.psi.value;
        sample.along_v[channel] = crossing + across.bubble.value * basis_v.psi.derivative;
    }
    return OperationStatus::success();
}

} // namespace stxlib::conv
