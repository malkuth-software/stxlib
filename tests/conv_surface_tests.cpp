// Tests of stxlib::conv::Surface (include/stxlib/conv.hpp), the surface of GUI.Forms' 3D
// plots. The same contracts stx_conv's tests/surface/surface.cpp held for the surface this one
// restates: interpolation through every node, cubic reproduction with the cubic closure, seams
// keeping kinks, derivatives against central differences, monotone data staying monotone and
// bounded under the continuous bubble, the periodic closure (and the far-out wrap of
// A-stx-codecs-01-F3), and refusals that change nothing. Bit identity with stx_conv's surface is
// checked in stx, where both exist (stx_raster3d/tests/surface_parity.cpp).

#include "stxlib/conv.hpp"

#include "test_support.hpp"

#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace {

namespace conv = stxlib::conv;
using stxlib::MutableView;
using stxlib::u8;
using stxlib::usize;
using stxlib::View;

conv::SurfaceShape shape_of(usize nu, usize nv, usize channels, bool periodic) {
    conv::SurfaceShape shape;
    shape.nodes_u = nu;
    shape.nodes_v = nv;
    shape.channels = channels;
    shape.periodic_u = periodic;
    shape.closure = conv::SurfaceClosure::cubic;
    shape.bubble = conv::SurfaceBubble::continuous;
    return shape;
}

conv::Surface made(const conv::SurfaceShape& shape) {
    stxlib::OperationResult<conv::Surface> result = conv::Surface::make(shape);
    CHECK(result.succeeded());
    if (result.failed()) return conv::Surface();
    return std::move(result).take_value();
}

bool compiled(conv::Surface& surface, const std::vector<double>& nodes, const std::vector<u8>& seams_u = {},
              const std::vector<u8>& seams_v = {}) {
    const stxlib::OperationStatus status = surface.compile(View<double>(nodes.data(), nodes.size()),
                                                           View<u8>(seams_u.data(), seams_u.size()),
                                                           View<u8>(seams_v.data(), seams_v.size()));
    return status.succeeded();
}

bool at(const conv::Surface& surface, double u, double v, double* values, usize count) {
    return surface.evaluate(u, v, MutableView<double>(values, count)).succeeded();
}

// A fixed pseudo-random sequence in [0, 1).
struct Sequence final {
    std::uint64_t state = 0x9E3779B97F4A7C15ULL;
    double next() {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        const std::uint64_t high = state >> 11U;
        const double value = static_cast<double>(high) / 9007199254740992.0;
        return value;
    }
};

void interpolates_nodes() {
    for (usize pass = 0U; pass < 2U; ++pass) {
        const bool periodic = pass == 1U;
        const usize nu = 9U;
        const usize nv = 7U;
        const usize channels = 3U;
        std::vector<double> nodes(nu * nv * channels, 0.0);
        Sequence sequence;
        for (double& node : nodes) node = sequence.next() * 4.0 - 2.0;
        conv::Surface surface = made(shape_of(nu, nv, channels, periodic));
        CHECK(compiled(surface, nodes) && surface.ready());
        double values[4]{};
        double worst = 0.0;
        for (usize v = 0U; v < nv; ++v) {
            for (usize u = 0U; u < nu; ++u) {
                CHECK(at(surface, static_cast<double>(u), static_cast<double>(v), values, 4));
                for (usize channel = 0U; channel < channels; ++channel) {
                    const double expected = nodes[(v * nu + u) * channels + channel];
                    worst = std::fmax(worst, std::fabs(values[channel] - expected));
                }
            }
        }
        CHECK(worst < 1e-12);
        conv::SurfaceSample sample;
        CHECK(surface.evaluate_with_derivatives(2.0, 3.0, sample).succeeded());
        CHECK(std::fabs(sample.value[1] - nodes[(3U * nu + 2U) * channels + 1U]) < 1e-12);
    }
}

double cubic(double x) {
    const double value = 0.002 * x * x * x + 0.05 * x * x + x;
    return value;
}

void reproduces_cubics() {
    const usize nu = 12U;
    const usize nv = 2U;
    std::vector<double> nodes(nu * nv, 0.0);
    for (usize v = 0U; v < nv; ++v) {
        for (usize u = 0U; u < nu; ++u) nodes[v * nu + u] = cubic(static_cast<double>(u));
    }
    conv::Surface surface = made(shape_of(nu, nv, 1U, false));
    CHECK(compiled(surface, nodes));
    double value[1]{};
    double worst = 0.0;
    for (usize step = 0U; step <= 110U; ++step) {
        const double u = static_cast<double>(step) * 0.1;
        CHECK(at(surface, u, 0.5, value, 1));
        worst = std::fmax(worst, std::fabs(value[0] - cubic(u)));
    }
    CHECK(worst < 1e-10);
}

// Two linear pieces with a kink at node 5.
double kinked(double x) {
    const double value = x <= 5.0 ? x : 5.0 + 3.0 * (x - 5.0);
    return value;
}

void seams_keep_kinks() {
    const usize nu = 11U;
    const usize nv = 2U;
    std::vector<double> nodes(nu * nv, 0.0);
    for (usize v = 0U; v < nv; ++v) {
        for (usize u = 0U; u < nu; ++u) nodes[v * nu + u] = kinked(static_cast<double>(u));
    }
    std::vector<u8> seams(nu, 0U);
    seams[5] = 1U;
    conv::Surface seamed = made(shape_of(nu, nv, 1U, false));
    conv::Surface smooth = made(shape_of(nu, nv, 1U, false));
    CHECK(compiled(seamed, nodes, seams) && compiled(smooth, nodes));
    double value[1]{};
    double worst_seamed = 0.0;
    double worst_smooth = 0.0;
    for (usize step = 0U; step <= 100U; ++step) {
        const double u = static_cast<double>(step) * 0.1;
        CHECK(at(seamed, u, 0.0, value, 1));
        worst_seamed = std::fmax(worst_seamed, std::fabs(value[0] - kinked(u)));
        CHECK(at(smooth, u, 0.0, value, 1));
        worst_smooth = std::fmax(worst_smooth, std::fabs(value[0] - kinked(u)));
    }
    // With a seam each piece is reproduced and the kink stays sharp; without it the kink is
    // rounded.
    CHECK(worst_seamed < 1e-11);
    CHECK(worst_smooth > 1e-3);
}

double field(double u, double v, usize channel) {
    const double scale = static_cast<double>(channel + 1U);
    const double value = std::sin(0.3 * u * scale) * std::cos(0.25 * v) + 0.1 * u * v;
    return value;
}

void derivatives_match_differences() {
    const usize nu = 14U;
    const usize nv = 11U;
    const usize channels = 2U;
    std::vector<double> nodes(nu * nv * channels, 0.0);
    for (usize v = 0U; v < nv; ++v) {
        for (usize u = 0U; u < nu; ++u) {
            for (usize channel = 0U; channel < channels; ++channel) {
                nodes[(v * nu + u) * channels + channel] = field(static_cast<double>(u), static_cast<double>(v), channel);
            }
        }
    }
    conv::Surface surface = made(shape_of(nu, nv, channels, false));
    CHECK(compiled(surface, nodes));
    Sequence sequence;
    const double h = 1e-5;
    double worst = 0.0;
    double plus[4]{};
    double minus[4]{};
    for (usize trial = 0U; trial < 200U; ++trial) {
        // Inside a cell, away from its edges, where the surface is smooth.
        const double u = std::floor(sequence.next() * 12.0) + 0.1 + 0.8 * sequence.next();
        const double v = std::floor(sequence.next() * 9.0) + 0.1 + 0.8 * sequence.next();
        conv::SurfaceSample sample;
        CHECK(surface.evaluate_with_derivatives(u, v, sample).succeeded());
        CHECK(at(surface, u + h, v, plus, 4) && at(surface, u - h, v, minus, 4));
        for (usize channel = 0U; channel < channels; ++channel) {
            const double difference = (plus[channel] - minus[channel]) / (2.0 * h);
            worst = std::fmax(worst, std::fabs(difference - sample.along_u[channel]));
        }
        CHECK(at(surface, u, v + h, plus, 4) && at(surface, u, v - h, minus, 4));
        for (usize channel = 0U; channel < channels; ++channel) {
            const double difference = (plus[channel] - minus[channel]) / (2.0 * h);
            worst = std::fmax(worst, std::fabs(difference - sample.along_v[channel]));
        }
    }
    CHECK(worst < 1e-6);
}

void monotone_stays_monotone() {
    const usize nu = 16U;
    const usize nv = 2U;
    Sequence sequence;
    for (usize trial = 0U; trial < 20U; ++trial) {
        std::vector<double> line(nu, 0.0);
        double level = 0.0;
        for (usize u = 0U; u < nu; ++u) {
            // Steps, plateaus and jumps.
            const double draw = sequence.next();
            const double step = draw < 0.4 ? 0.0 : draw < 0.8 ? sequence.next() : 5.0 * sequence.next();
            level = level + step;
            line[u] = level;
        }
        std::vector<double> nodes(nu * nv, 0.0);
        for (usize v = 0U; v < nv; ++v) {
            for (usize u = 0U; u < nu; ++u) nodes[v * nu + u] = line[u];
        }
        conv::Surface surface = made(shape_of(nu, nv, 1U, false));
        CHECK(compiled(surface, nodes));
        double value[1]{};
        double previous = -std::numeric_limits<double>::infinity();
        bool monotone = true;
        bool bounded = true;
        for (usize step = 0U; step <= 1500U; ++step) {
            const double u = static_cast<double>(step) * 0.01;
            CHECK(at(surface, u, 0.25, value, 1));
            if (value[0] < previous - 1e-12) monotone = false;
            if (value[0] < line.front() - 1e-12 || value[0] > line.back() + 1e-12) bounded = false;
            previous = value[0];
        }
        CHECK(monotone);
        CHECK(bounded);
    }
}

void periodic_closure() {
    const usize nu = 12U;
    const usize nv = 3U;
    const usize channels = 2U;
    std::vector<double> nodes(nu * nv * channels, 0.0);
    const double turn = 6.283185307179586;
    for (usize v = 0U; v < nv; ++v) {
        for (usize u = 0U; u < nu; ++u) {
            const double angle = turn * static_cast<double>(u) / static_cast<double>(nu);
            const double radius = 1.0 + 0.25 * static_cast<double>(v);
            nodes[(v * nu + u) * channels] = radius * std::cos(angle);
            nodes[(v * nu + u) * channels + 1U] = radius * std::sin(angle);
        }
    }
    conv::Surface surface = made(shape_of(nu, nv, channels, true));
    CHECK(compiled(surface, nodes) && surface.cells_u() == nu);
    double end[4]{};
    double start[4]{};
    double wrapped[4]{};
    CHECK(at(surface, static_cast<double>(nu) - 1e-9, 1.5, end, 4) && at(surface, 0.0, 1.5, start, 4));
    CHECK(std::fabs(end[0] - start[0]) < 1e-7 && std::fabs(end[1] - start[1]) < 1e-7);
    CHECK(at(surface, -0.5, 1.5, wrapped, 4) && at(surface, static_cast<double>(nu) - 0.5, 1.5, end, 4));
    CHECK(wrapped[0] == end[0] && wrapped[1] == end[1]);
    double worst_radius = 0.0;
    for (usize step = 0U; step < 120U; ++step) {
        const double u = static_cast<double>(step) * 0.1;
        CHECK(at(surface, u, 0.0, end, 4));
        worst_radius = std::fmax(worst_radius, std::fabs(std::hypot(end[0], end[1]) - 1.0));
    }
    CHECK(worst_radius < 1e-2);

    // A-stx-codecs-01-F3: far out, the wrap's quotient rounds and its remainder can fall below
    // zero (here -2 for three cells). The coordinate is clamped into the first cell instead of
    // converting a negative cell index.
    const usize small_u = 3U;
    std::vector<double> small_nodes(small_u * nv, 0.0);
    for (usize v = 0U; v < nv; ++v) {
        for (usize u = 0U; u < small_u; ++u) small_nodes[v * small_u + u] = static_cast<double>(u);
    }
    conv::Surface small = made(shape_of(small_u, nv, 1U, true));
    CHECK(compiled(small, small_nodes));
    double far[1]{-7.0};
    double origin[1]{-7.0};
    conv::SurfaceSample far_sample;
    CHECK(at(small, 13510798882111490.0, 1.0, far, 1) && at(small, 0.0, 1.0, origin, 1) && far[0] == origin[0]);
    CHECK(small.evaluate_with_derivatives(13510798882111490.0, 1.0, far_sample).succeeded() &&
          far_sample.value[0] == origin[0]);
}

void refusals() {
    // One node along u, five channels, two nodes around a periodic u.
    CHECK(conv::Surface::make(shape_of(1U, 4U, 1U, false)).failed());
    CHECK(conv::Surface::make(shape_of(4U, 4U, 5U, false)).failed());
    CHECK(conv::Surface::make(shape_of(2U, 4U, 1U, true)).failed());
    // Sizes whose product overflows.
    const usize huge = static_cast<usize>(-1) / 2U;
    const stxlib::OperationResult<conv::Surface> oversized = conv::Surface::make(shape_of(huge, huge, 4U, false));
    CHECK(oversized.failed() && (*oversized.error()).kind() == stxlib::ErrorKind::limit_exceeded);

    const usize nu = 5U;
    const usize nv = 4U;
    std::vector<double> nodes(nu * nv, 1.0);
    conv::Surface surface = made(shape_of(nu, nv, 1U, false));
    double value[1]{-7.0};
    // An unprepared surface refuses evaluation and writes nothing.
    CHECK(!at(surface, 1.0, 1.0, value, 1) && value[0] == -7.0);
    // A short lattice is refused and the surface stays unprepared.
    CHECK(surface.compile(View<double>(nodes.data(), nodes.size() - 1U), View<u8>(), View<u8>()).failed() &&
          !surface.ready());
    CHECK(compiled(surface, nodes));
    // A non-finite node is refused and the compiled surface is kept.
    nodes[7] = std::numeric_limits<double>::quiet_NaN();
    CHECK(!compiled(surface, nodes) && surface.ready());
    CHECK(at(surface, 1.0, 1.0, value, 1) && value[0] == 1.0);
    nodes[7] = 1e101;
    const stxlib::OperationStatus too_large = surface.compile(View<double>(nodes.data(), nodes.size()), View<u8>(), View<u8>());
    CHECK(too_large.failed() && (*too_large.error()).kind() == stxlib::ErrorKind::out_of_range);
    nodes[7] = 1.0;
    // A seam table of the wrong length.
    CHECK(!compiled(surface, nodes, std::vector<u8>{0U, 0U}));
    value[0] = -7.0;
    // A non-finite coordinate, and a short output.
    CHECK(!at(surface, std::numeric_limits<double>::quiet_NaN(), 1.0, value, 1) && value[0] == -7.0);
    CHECK(!at(surface, 1.0, 1.0, value, 0));
    conv::SurfaceSample sample;
    CHECK(surface.evaluate_with_derivatives(1.0, std::numeric_limits<double>::infinity(), sample).failed());
    conv::Surface moved(std::move(surface));
    CHECK(moved.ready() && !surface.ready() && surface.cells_u() == 0U && surface.shape().channels == 0U);
    CHECK(!compiled(surface, nodes));
    // A constant lattice gives a constant surface.
    CHECK(at(moved, 1.5, 1.5, value, 1) && std::fabs(value[0] - 1.0) < 1e-12);
    CHECK(moved.storage_bytes() > 0U && surface.storage_bytes() == 0U);
}

} // namespace

int main() {
    interpolates_nodes();
    reproduces_cubics();
    seams_keep_kinks();
    derivatives_match_differences();
    monotone_stays_monotone();
    periodic_closure();
    refusals();
    return stxlib_tests::finish("stxlib conv surface");
}
