// Tests of stxlib::drape (include/stxlib/drape.hpp), one class of defect each:
//
// - tiers: every SIMD tier this machine runs gives the scalar tier's bits (the stated bound is
//   zero), through detail::relax_with, on fuzzed problems whose box widths cover every tail
//   length of every tier, with one workspace per tier reused across all of them (stale scratch
//   would show); the public relax, at the selected level, gives the same bits.
// - the sheet stays a graph over its obstacle: on fuzzed problems (sharp pins, contact, starts
//   below the obstacle, boxes on and past the lattice's edges, subnormal inputs), every node of
//   the box ends at or above the obstacle, every value the call wrote is finite and not
//   subnormal, and nothing outside the box moves. A height field holds one height per node, so
//   it cannot pass through itself; what could break is a node going below the obstacle, a value
//   going non-finite, or the solve leaking past its held ring.
// - the rate: from a feasible start, E(z_n) - E* stays within Nesterov's bound (drape.hpp),
//   against a binary64 reference minimum. Wrong constants, a wrong momentum or a wrong
//   projection break it.
// - determinism: a solve repeated, n calls of one sweep against one call of n, the same problem
//   on several threads at once (a workspace each), and disjoint boxes of one sheet solved on
//   several threads at once against the same boxes solved in turn: the same bits each time.
// - refusals: each refused call returns invalid_argument and leaves the sheet's bits unchanged.
//
// Across processes and hosts, tests/bit_identity.cpp's drape.relax line holds the bits.

#include "stxlib/drape.hpp"
#include "stxlib/error.hpp"
#include "stxlib/simd.hpp"

#include "algorithms/drape/kernels.hpp"
#include "algorithms/drape/relax.hpp"

#include "core/checked.hpp"
#include "forced_level.hpp"
#include "test_support.hpp"
#include "threads_available.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <thread>
#include <vector>

namespace {

namespace drape = stxlib::drape;
using stxlib::u32;
using stxlib::u64;
using stxlib::usize;

struct Random final {
    u64 state = 0x2545f4914f6cdd1dull;
    STXLIB_MODULAR u32 next() {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        const u32 result = static_cast<u32>(state >> 33);
        return result;
    }
    // [0, 1).
    float unit() {
        const float result = static_cast<float>(next() >> 8) * (1.0f / 16777216.0f);
        return result;
    }
    usize below(const usize bound) {
        const usize result = static_cast<usize>(next()) % bound;
        return result;
    }
};

struct Problem final {
    drape::Lattice lattice;
    drape::Box box;
    drape::Plate plate;
    usize sweeps = 0;
    std::vector<float> obstacle;
    std::vector<float> load;
    std::vector<float> height;
    std::vector<float> lookahead;
};

[[nodiscard]] drape::Ground ground_of(const Problem& problem) {
    const drape::Ground result{stxlib::View<float>(problem.obstacle.data(), problem.obstacle.size()),
                               stxlib::View<float>(problem.load.data(), problem.load.size())};
    return result;
}

[[nodiscard]] drape::Sheet sheet_of(Problem& problem) {
    const drape::Sheet result{stxlib::MutableView<float>(problem.height.data(), problem.height.size()),
                              stxlib::MutableView<float>(problem.lookahead.data(), problem.lookahead.size())};
    return result;
}

[[nodiscard]] bool same_bits(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.size() != b.size()) return false;
    const bool result = std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0;
    return result;
}

[[nodiscard]] bool same_bits(const float a, const float b) {
    const bool result = std::memcmp(&a, &b, sizeof(float)) == 0;
    return result;
}

[[nodiscard]] bool subnormal(const float value) {
    const bool result = value != 0.0f && std::fabs(value) < std::numeric_limits<float>::min();
    return result;
}

// Zero of the value's sign when it is subnormal (the contract's reading, restated).
[[nodiscard]] float flushed(const float value) {
    if (!subnormal(value)) return value;
    const float result = std::signbit(value) ? -0.0f : 0.0f;
    return result;
}

[[nodiscard]] usize lesser(const usize a, const usize b) { return b < a ? b : a; }
[[nodiscard]] usize greater(const usize a, const usize b) { return a < b ? b : a; }

// The box clipped to the interior, and the regions drape.hpp names, restated.
[[nodiscard]] drape::Box clipped(const Problem& problem) {
    const drape::Box result{greater(problem.box.left, 1), greater(problem.box.top, 1),
                            lesser(problem.box.right, problem.lattice.columns - 1),
                            lesser(problem.box.bottom, problem.lattice.rows - 1)};
    return result;
}

[[nodiscard]] bool empty(const drape::Box& box) {
    const bool result = box.left >= box.right || box.top >= box.bottom;
    return result;
}

[[nodiscard]] bool inside(const drape::Box& box, const usize i, const usize j) {
    const bool result = i >= box.left && i < box.right && j >= box.top && j < box.bottom;
    return result;
}

// The box grown by two, clipped to the lattice: where a call reads the lookahead.
[[nodiscard]] drape::Box reach_of(const Problem& problem, const drape::Box& g) {
    const drape::Box band{greater(g.left - 1, 1), greater(g.top - 1, 1), lesser(g.right + 1, problem.lattice.columns - 1),
                          lesser(g.bottom + 1, problem.lattice.rows - 1)};
    const drape::Box result{band.left - 1, band.top - 1, band.right + 1, band.bottom + 1};
    return result;
}

// A fuzzed problem. `widest` bounds the lattice's columns; `subnormals` plants subnormal values
// in every field.
[[nodiscard]] Problem make_problem(Random& random, const usize widest, const bool subnormals) {
    Problem problem;
    const usize columns = 3 + random.below(widest - 2);
    const usize rows = 3 + random.below(27);
    problem.lattice = drape::Lattice{columns, rows};
    const float b = random.unit();
    const float s = random.unit();
    problem.plate = drape::Plate{30.0f * b * b, 3.0f * random.unit(), 0.005f + 0.5f * s * s};
    const usize count = columns * rows;
    problem.obstacle.assign(count, 0.0f);
    problem.load.assign(count, 0.0f);
    problem.height.assign(count, 0.0f);
    problem.lookahead.assign(count, 0.0f);
    const float level = -3.0f + 2.0f * random.unit();
    const usize bumps = random.below(5);
    float centre_x[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float centre_y[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float radius[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    float lift[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    for (usize n = 0; n < bumps; ++n) {
        centre_x[n] = static_cast<float>(columns) * random.unit();
        centre_y[n] = static_cast<float>(rows) * random.unit();
        radius[n] = 1.5f + 6.0f * random.unit();
        lift[n] = 1.0f + 5.0f * random.unit();
    }
    const float amplitude = 4.0f * random.unit();
    const usize start = random.below(3);
    for (usize j = 0; j < rows; ++j) {
        for (usize i = 0; i < columns; ++i) {
            const usize k = j * columns + i;
            float top = level;
            for (usize n = 0; n < bumps; ++n) {
                const float dx = (static_cast<float>(i) - centre_x[n]) / radius[n];
                const float dy = (static_cast<float>(j) - centre_y[n]) / radius[n];
                const float cap = lift[n] * (1.0f - dx * dx - dy * dy);
                if (cap > top) top = cap;
            }
            // Sharp pins: single nodes far above their neighbours.
            if (random.below(40) == 0) top = 4.0f + 3.0f * random.unit();
            problem.obstacle[k] = top;
            problem.load[k] = amplitude * (2.0f * random.unit() - 1.0f);
            if (start == 1) problem.height[k] = 12.0f * random.unit() - 6.0f;
            if (start == 2) problem.height[k] = top + random.unit();
            problem.lookahead[k] = problem.height[k];
            if (start == 1 && random.below(2) == 0) problem.lookahead[k] = 12.0f * random.unit() - 6.0f;
        }
    }
    if (subnormals) {
        const float tiny = 1e-40f;
        for (usize n = 0; n < 6; ++n) {
            problem.obstacle[random.below(count)] = random.below(2) == 0 ? tiny : -tiny;
            problem.load[random.below(count)] = random.below(2) == 0 ? tiny : -tiny;
            problem.height[random.below(count)] = random.below(2) == 0 ? tiny : -tiny;
            problem.lookahead[random.below(count)] = random.below(2) == 0 ? tiny : -tiny;
        }
    }
    const usize shape = random.below(4);
    if (shape == 0) {
        problem.box = drape::Box{0, 0, columns, rows};
    } else {
        const usize left = random.below(columns + 1);
        const usize top = random.below(rows + 1);
        problem.box = drape::Box{left, top, left + random.below(columns + 2), top + random.below(rows + 2)};
    }
    problem.sweeps = random.below(48);
    return problem;
}

// ---- tiers ----------------------------------------------------------------------

void tiers_identical() {
    const stxlib::simd::Level hardware = stxlib::simd::hardware_level();
    const drape::detail::Kernels& scalar = drape::detail::kernels_for(stxlib::simd::Level::scalar);
    const stxlib::simd::Level levels[2] = {stxlib::simd::Level::vector128, stxlib::simd::Level::avx2_fma};
    drape::Workspace scalar_workspace;
    drape::Workspace tier_workspace[2];
    drape::Workspace public_workspace;
    Random random;
    int differing = 0;
    for (usize n = 0; n < 300; ++n) {
        const Problem problem = make_problem(random, n % 2 == 0 ? 40 : 90, n % 5 == 0);
        Problem want = problem;
        const stxlib::OperationStatus solved =
            drape::detail::relax_with(scalar, want.lattice, want.box, want.sweeps, want.plate, ground_of(want),
                                      sheet_of(want), scalar_workspace);
        CHECK(solved.succeeded());
        for (usize t = 0; t < 2; ++t) {
            if (static_cast<int>(levels[t]) > static_cast<int>(hardware)) continue;
            Problem got = problem;
            const drape::detail::Kernels& kernels = drape::detail::kernels_for(levels[t]);
            const stxlib::OperationStatus tier = drape::detail::relax_with(
                kernels, got.lattice, got.box, got.sweeps, got.plate, ground_of(got), sheet_of(got), tier_workspace[t]);
            CHECK(tier.succeeded());
            if (!same_bits(got.height, want.height) || !same_bits(got.lookahead, want.lookahead)) differing = differing + 1;
        }
        Problem selected = problem;
        const stxlib::OperationStatus relaxed = drape::relax(selected.lattice, selected.box, selected.sweeps, selected.plate,
                                                             ground_of(selected), sheet_of(selected), public_workspace);
        CHECK(relaxed.succeeded());
        if (!same_bits(selected.height, want.height) || !same_bits(selected.lookahead, want.lookahead)) {
            differing = differing + 1;
        }
    }
    CHECK(differing == 0);
}

// ---- the sheet stays a graph over its obstacle ----------------------------------

void sheet_stays_over_obstacle() {
    Random random;
    random.state = 0x6a09e667f3bcc909ull;
    drape::Workspace workspace;
    int below = 0;
    int unclean = 0;
    int moved_outside = 0;
    for (usize n = 0; n < 600; ++n) {
        const Problem before = make_problem(random, 60, n % 3 == 0);
        Problem after = before;
        const stxlib::OperationStatus solved = drape::relax(after.lattice, after.box, after.sweeps, after.plate,
                                                            ground_of(after), sheet_of(after), workspace);
        CHECK(solved.succeeded());
        const drape::Box g = clipped(before);
        const bool active = !empty(g) && before.sweeps > 0;
        const drape::Box reach = active ? reach_of(before, g) : drape::Box{};
        const usize columns = before.lattice.columns;
        for (usize j = 0; j < before.lattice.rows; ++j) {
            for (usize i = 0; i < columns; ++i) {
                const usize k = j * columns + i;
                if (active && inside(g, i, j)) {
                    if (after.height[k] < flushed(before.obstacle[k])) below = below + 1;
                    if (!std::isfinite(after.height[k]) || !std::isfinite(after.lookahead[k]) || subnormal(after.height[k]) ||
                        subnormal(after.lookahead[k])) {
                        unclean = unclean + 1;
                    }
                    continue;
                }
                if (!same_bits(after.height[k], before.height[k])) moved_outside = moved_outside + 1;
                const float held = active && inside(reach, i, j) ? flushed(before.lookahead[k]) : before.lookahead[k];
                if (!same_bits(after.lookahead[k], held)) moved_outside = moved_outside + 1;
            }
        }
    }
    CHECK(below == 0);
    CHECK(unclean == 0);
    CHECK(moved_outside == 0);
}

// ---- the rate -------------------------------------------------------------------

// The plate energy over the box g (drape.hpp), in binary64, with the ring held: bending over the
// band (g grown by one, inside the interior), tension over every lattice edge with an end in g,
// spring over g.
[[nodiscard]] double energy(const Problem& problem, const drape::Box& g, const std::vector<double>& z) {
    const usize columns = problem.lattice.columns;
    const double bending = problem.plate.bending;
    const double tension = problem.plate.tension;
    const double spring = problem.plate.spring;
    const drape::Box band{greater(g.left - 1, 1), greater(g.top - 1, 1), lesser(g.right + 1, columns - 1),
                          lesser(g.bottom + 1, problem.lattice.rows - 1)};
    double bend = 0.0;
    for (usize j = band.top; j < band.bottom; ++j) {
        for (usize i = band.left; i < band.right; ++i) {
            const usize k = j * columns + i;
            const double lap = (z[k - 1] + z[k + 1] + z[k - columns] + z[k + columns] - 4.0 * z[k]) / 16.0;
            bend = bend + lap * lap;
        }
    }
    double stretch = 0.0;
    double pull = 0.0;
    for (usize j = g.top; j < g.bottom; ++j) {
        for (usize i = g.left; i < g.right; ++i) {
            const usize k = j * columns + i;
            const double east = z[k] - z[k + 1];
            const double south = z[k] - z[k + columns];
            stretch = stretch + east * east + south * south;
            if (!inside(g, i - 1, j)) stretch = stretch + (z[k] - z[k - 1]) * (z[k] - z[k - 1]);
            if (!inside(g, i, j - 1)) stretch = stretch + (z[k] - z[k - columns]) * (z[k] - z[k - columns]);
            const double off = z[k] - static_cast<double>(problem.load[k]);
            pull = pull + off * off;
        }
    }
    const double result = 0.5 * bending * bend + 0.5 * tension * stretch / 16.0 + 0.5 * spring * pull;
    return result;
}

// The same iteration in binary64, for the reference minimum.
void reference_relax(const Problem& problem, const drape::Box& g, const usize sweeps, std::vector<double>& z,
                     std::vector<double>& y) {
    const usize columns = problem.lattice.columns;
    const double bending = problem.plate.bending;
    const double tension = problem.plate.tension;
    const double spring = problem.plate.spring;
    const double bound = spring + tension / 2.0 + bending / 4.0;
    const double momentum = (std::sqrt(bound) - std::sqrt(spring)) / (std::sqrt(bound) + std::sqrt(spring));
    const drape::Box band{greater(g.left - 1, 1), greater(g.top - 1, 1), lesser(g.right + 1, columns - 1),
                          lesser(g.bottom + 1, problem.lattice.rows - 1)};
    std::vector<double> c(z.size(), 0.0);
    for (usize n = 0; n < sweeps; ++n) {
        for (usize j = band.top; j < band.bottom; ++j) {
            for (usize i = band.left; i < band.right; ++i) {
                const usize k = j * columns + i;
                c[k] = (y[k - 1] + y[k + 1] + y[k - columns] + y[k + columns] - 4.0 * y[k]) / 16.0;
            }
        }
        for (usize j = g.top; j < g.bottom; ++j) {
            for (usize i = g.left; i < g.right; ++i) {
                const usize k = j * columns + i;
                const double d = (c[k - 1] + c[k + 1] + c[k - columns] + c[k + columns] - 4.0 * c[k]) / 16.0;
                const double force = tension * c[k] - bending * d + spring * (static_cast<double>(problem.load[k]) - y[k]);
                double next = y[k] + force / bound;
                if (next < static_cast<double>(problem.obstacle[k])) next = static_cast<double>(problem.obstacle[k]);
                y[k] = next + momentum * (next - z[k]);
                z[k] = next;
            }
        }
    }
}

[[nodiscard]] std::vector<double> widened(const std::vector<float>& values) {
    std::vector<double> result(values.size(), 0.0);
    for (usize k = 0; k < values.size(); ++k) result[k] = static_cast<double>(values[k]);
    return result;
}

void converges_at_rate() {
    Random random;
    random.state = 0xbb67ae8584caa73bull;
    drape::Workspace workspace;
    int outside_bound = 0;
    int checked = 0;
    for (usize n = 0; n < 12; ++n) {
        Problem problem = make_problem(random, 20, false);
        // A feasible start, with the lookahead at the height (drape.hpp's rate).
        for (usize k = 0; k < problem.height.size(); ++k) {
            if (problem.height[k] < problem.obstacle[k]) problem.height[k] = problem.obstacle[k];
            problem.lookahead[k] = problem.height[k];
        }
        const drape::Box g = clipped(problem);
        if (empty(g)) continue;
        std::vector<double> best = widened(problem.height);
        std::vector<double> best_ahead = best;
        // About 70 e-folds at the largest sqrt(L / spring) the generator makes (42).
        reference_relax(problem, g, 3000, best, best_ahead);
        const double minimum = energy(problem, g, best);
        const std::vector<double> start = widened(problem.height);
        double distance = 0.0;
        for (usize j = g.top; j < g.bottom; ++j) {
            for (usize i = g.left; i < g.right; ++i) {
                const usize k = j * problem.lattice.columns + i;
                distance = distance + (start[k] - best[k]) * (start[k] - best[k]);
            }
        }
        const double spring = problem.plate.spring;
        const double bound = spring + problem.plate.tension / 2.0 + problem.plate.bending / 4.0;
        const double rate = 1.0 - std::sqrt(spring / bound);
        const double initial = energy(problem, g, start) - minimum + 0.5 * spring * distance;
        const double floor = 1e-5 * (std::fabs(minimum) + initial) + 1e-6;
        double factor = 1.0;
        for (usize sweep = 1; sweep <= 256; ++sweep) {
            const stxlib::OperationStatus solved = drape::relax(problem.lattice, problem.box, 1, problem.plate,
                                                                ground_of(problem), sheet_of(problem), workspace);
            CHECK(solved.succeeded());
            factor = factor * rate;
            if ((sweep & (sweep - 1)) != 0 || factor < 1e-4) continue;
            const double gap = energy(problem, g, widened(problem.height)) - minimum;
            checked = checked + 1;
            if (gap > factor * initial + floor) outside_bound = outside_bound + 1;
        }
    }
    CHECK(checked > 0);
    CHECK(outside_bound == 0);
}

// ---- determinism ----------------------------------------------------------------

void solve(Problem& problem, drape::Workspace& workspace) {
    const stxlib::OperationStatus solved = drape::relax(problem.lattice, problem.box, problem.sweeps, problem.plate,
                                                        ground_of(problem), sheet_of(problem), workspace);
    CHECK(solved.succeeded());
}

struct Job final {
    Problem* problem = nullptr;
};

void solve_job(Job* const job) {
    drape::Workspace workspace;
    solve(*(*job).problem, workspace);
}

// One box of a sheet that other threads solve other boxes of at the same time.
struct PartJob final {
    Problem* sheet = nullptr;
    drape::Box box;
};

void solve_part(PartJob* const job) {
    Problem& sheet = *(*job).sheet;
    drape::Workspace workspace;
    const stxlib::OperationStatus solved =
        drape::relax(sheet.lattice, (*job).box, sheet.sweeps, sheet.plate, ground_of(sheet), sheet_of(sheet), workspace);
    CHECK(solved.succeeded());
}

// A large problem without subnormals, the whole interior, 40 sweeps.
[[nodiscard]] Problem large_problem(Random& random) {
    Problem problem = make_problem(random, 90, false);
    problem.box = drape::Box{0, 0, problem.lattice.columns, problem.lattice.rows};
    problem.sweeps = 40;
    return problem;
}

void deterministic() {
    Random random;
    random.state = 0x3c6ef372fe94f82bull;
    const Problem problem = large_problem(random);
    drape::Workspace workspace;
    Problem first = problem;
    solve(first, workspace);
    Problem again = problem;
    solve(again, workspace);
    CHECK(same_bits(first.height, again.height) && same_bits(first.lookahead, again.lookahead));

    // n calls of one sweep against one call of n: the state is the height and the lookahead.
    Problem stepped = problem;
    stepped.sweeps = 1;
    for (usize n = 0; n < problem.sweeps; ++n) solve(stepped, workspace);
    CHECK(same_bits(first.height, stepped.height) && same_bits(first.lookahead, stepped.lookahead));
    if (stxlib_tests::skipped_without_threads("drape: deterministic: on threads")) return;

    // The same problem on eight threads at once, a workspace each.
    Problem copies[8];
    Job jobs[8];
    std::vector<std::thread> threads;
    for (usize t = 0; t < 8; ++t) {
        copies[t] = problem;
        jobs[t].problem = &copies[t];
        threads.emplace_back(&solve_job, &jobs[t]);
    }
    for (std::thread& thread : threads) thread.join();
    int differing = 0;
    for (const Problem& copy : copies) {
        if (!same_bits(copy.height, first.height) || !same_bits(copy.lookahead, first.lookahead)) differing = differing + 1;
    }
    CHECK(differing == 0);

    // Disjoint boxes of one sheet, four nodes apart (a box reads the lookahead two nodes out), on
    // four threads at once and in turn.
    Problem shared;
    shared.lattice = drape::Lattice{64, 48};
    const usize count = 64 * 48;
    shared.obstacle.assign(count, -1.0f);
    shared.load.assign(count, 0.0f);
    shared.height.assign(count, 0.0f);
    shared.lookahead.assign(count, 0.0f);
    for (usize k = 0; k < count; ++k) {
        shared.load[k] = 4.0f * random.unit() - 2.0f;
        if (random.below(9) == 0) shared.obstacle[k] = 1.5f * random.unit();
    }
    shared.plate = drape::Plate{3.7f, 0.523f, 0.01f};
    shared.sweeps = 30;
    const drape::Box boxes[4] = {{1, 1, 30, 22}, {34, 1, 63, 22}, {1, 26, 30, 47}, {34, 26, 63, 47}};
    Problem in_turn = shared;
    for (const drape::Box& box : boxes) {
        in_turn.box = box;
        solve(in_turn, workspace);
    }
    PartJob parts[4];
    std::vector<std::thread> part_threads;
    for (usize t = 0; t < 4; ++t) {
        parts[t].sheet = &shared;
        parts[t].box = boxes[t];
        part_threads.emplace_back(&solve_part, &parts[t]);
    }
    for (std::thread& thread : part_threads) thread.join();
    CHECK(same_bits(shared.height, in_turn.height) && same_bits(shared.lookahead, in_turn.lookahead));
}

// ---- refusals -------------------------------------------------------------------

[[nodiscard]] bool refused_unchanged(const stxlib::OperationStatus& status, const Problem& before, const Problem& after) {
    if (status.succeeded()) return false;
    const bool invalid = (*status.error()).kind() == stxlib::ErrorKind::invalid_argument;
    const bool result = invalid && same_bits(before.height, after.height) && same_bits(before.lookahead, after.lookahead);
    return result;
}

[[nodiscard]] stxlib::OperationStatus run(Problem& problem, drape::Workspace& workspace) {
    const stxlib::OperationStatus result = drape::relax(problem.lattice, problem.box, problem.sweeps, problem.plate,
                                                        ground_of(problem), sheet_of(problem), workspace);
    return result;
}

void refusals() {
    Random random;
    random.state = 0xa54ff53a5f1d36f1ull;
    Problem base = make_problem(random, 20, false);
    base.lattice = drape::Lattice{12, 9};
    const usize count = 12 * 9;
    base.obstacle.assign(count, -1.0f);
    base.load.assign(count, 0.5f);
    base.height.assign(count, 0.25f);
    base.lookahead.assign(count, 0.25f);
    base.box = drape::Box{4, 3, 8, 6};
    base.sweeps = 5;
    base.plate = drape::Plate{1.0f, 0.5f, 0.01f};
    drape::Workspace workspace;
    {
        Problem p = base;
        p.lattice = drape::Lattice{2, 54};
        CHECK(refused_unchanged(run(p, workspace), base, p));
    }
    {
        Problem p = base;
        p.lattice = drape::Lattice{13, 9};
        CHECK(refused_unchanged(run(p, workspace), base, p));
    }
    {
        // The lookahead is the height's storage.
        Problem p = base;
        const drape::Sheet same{stxlib::MutableView<float>(p.height.data(), count),
                                stxlib::MutableView<float>(p.height.data(), count)};
        const stxlib::OperationStatus status = drape::relax(p.lattice, p.box, p.sweeps, p.plate, ground_of(p), same, workspace);
        CHECK(refused_unchanged(status, base, p));
    }
    {
        // The obstacle is the height's storage.
        Problem p = base;
        const drape::Ground ground{stxlib::View<float>(p.height.data(), count), stxlib::View<float>(p.load.data(), count)};
        const stxlib::OperationStatus status = drape::relax(p.lattice, p.box, p.sweeps, p.plate, ground, sheet_of(p), workspace);
        CHECK(refused_unchanged(status, base, p));
    }
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float infinity = std::numeric_limits<float>::infinity();
    const drape::Plate plates[6] = {{1.0f, 0.5f, 0.0f},  {-1.0f, 0.5f, 0.01f},    {1.0f, nan, 0.01f},
                                    {1.0f, 0.5f, 1e-40f}, {infinity, 0.5f, 0.01f}, {3e38f, 3e38f, 0.01f}};
    for (const drape::Plate& plate : plates) {
        Problem p = base;
        p.plate = plate;
        CHECK(refused_unchanged(run(p, workspace), base, p));
    }
    {
        // Not finite inside the box.
        Problem p = base;
        p.obstacle[4 * 12 + 5] = nan;
        CHECK(refused_unchanged(run(p, workspace), base, p));
    }
    {
        // Not finite in the lookahead two nodes left of the box, which a sweep reads.
        Problem p = base;
        p.lookahead[4 * 12 + 2] = infinity;
        Problem want = p;
        CHECK(refused_unchanged(run(p, workspace), want, p));
    }
    {
        // The same value three nodes out is not read: the call succeeds.
        Problem p = base;
        p.lookahead[4 * 12 + 1] = infinity;
        CHECK(run(p, workspace).succeeded());
    }
}

struct Section final {
    const char* name;
    void (*run)();
};

const Section sections[] = {
    {"tiers_identical", &tiers_identical},
    {"sheet_stays_over_obstacle", &sheet_stays_over_obstacle},
    {"converges_at_rate", &converges_at_rate},
    {"deterministic", &deterministic},
    {"refusals", &refusals},
};

} // namespace

int main(int argc, char** argv) {
    const int forced_level = stxlib_tests::forced_level_status(argc, argv);
    if (forced_level != 0) return forced_level;
    for (const Section& section : sections) {
        bool chosen = stxlib_tests::arguments_besides_level(argc, argv) == 1;
        for (int index = 1; index < argc; ++index) {
            if (stxlib_tests::is_level_argument(argc, argv, index)) continue;
            chosen = chosen || std::strcmp(argv[index], section.name) == 0;
        }
        if (!chosen) continue;
        section.run();
        std::printf("drape %s done\n", section.name);
    }
    return stxlib_tests::finish("stxlib drape");
}
