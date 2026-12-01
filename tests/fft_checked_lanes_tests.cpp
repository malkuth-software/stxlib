// The exhaustive checked-lane run (STXC C2; STXC-CPP-8, every index within
// its extent, by exhaustive checked execution over a finite,
// data-independent domain).
//
// Built only in the checked-lane configuration (CMake option
// STXLIB_FFT_CHECKED_LANES, which compiles the FFT with every lane helper
// checking the bytes it touches against the extents the transform's plan
// set up; src/algorithms/fft/checked_lanes.hpp). Configure that build with
// address sanitizer too (STXLIB_FFT_CHECKED_LANES turns it on for this
// program and the library): the lane helpers are checked exactly, the
// scalar subscripts and DIF's own intrinsic codelets by ASan's redzones,
// over the same exhaustive domain.
//
// The domain: which addresses a transform touches depends only on the size
// N, the mode, the precision, the engine, the SIMD level and the walk tier,
// never on the data (proofs/REPORT.md, "stx_fft lane extents"). So this
// program runs every combination for every power-of-two size from each
// mode's minimum up to checked_cap, through every public call (rfft, irfft,
// magnitude, and the _with_work forms on a caller's workspace of exactly
// work_size() reals), with plain data. A lane access outside the plan's
// extents fails fast; the program also checks that the lane-using engines
// were in fact checked (the extents' counter moved).
//
// The argument that every size above checked_cap repeats a pattern already
// run below it is in proofs/REPORT.md.
//
// Sharding (`--shard K/N`, tests/shard.hpp; owner: no test over a minute):
// the items are the (combination, size) pairs in the order main enumerates
// them, both precisions per item, and shard K runs the items whose index is
// K modulo N. The N shards partition the domain, so the proof holds when all
// N pass (CMakeLists.txt registers them, STXLIB_FFT_CHECKED_LANES_SHARDS).
// A plain mode sweep has 15 sizes, so with a shard count prime to 15 every
// shard gets its share of the largest sizes. Without --shard the program
// runs every item.

#include "stxlib/fft.hpp"
#include "stxlib/result.hpp"
#include "stxlib/simd.hpp"
#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

#include "algorithms/fft/checked_lanes.hpp"
#include "algorithms/fft/plan_state.hpp"
#include "shard.hpp"
#include "test_support.hpp"

#include <cstdio>
#include <vector>

namespace {

using stxlib::OperationResult;
using stxlib::usize;
using stxlib::View;
using stxlib::MutableView;
using stxlib::fft::Complex32;
using stxlib::fft::Complex64;
using stxlib::fft::Mode;
using stxlib::fft::Plan32;
using stxlib::fft::Plan64;
using stxlib::fft::detail::Engine;
using stxlib::fft::detail::Engines;
using stxlib::fft::detail::PlanAccess;
using stxlib::fft::detail::WalkOptions;
using stxlib::fft::detail::WalkTier;
using stxlib::simd::Level;

static_assert(stxlib::fft::detail::checked_lanes, "fft_checked_lanes_tests needs STXLIB_FFT_CHECKED_LANES=1");

// The largest size run: 2^16 (every pass shape of the walk, DIF's and
// DIT's schedules and BODFT's levels up to this size; REPORT.md says why the
// shapes above it repeat).
inline constexpr usize checked_cap = usize{1} << 16;

struct Combination final {
    Mode mode{Mode::plain};
    Level level{Level::scalar};
    Engines engines{};
    WalkOptions walk{};
    bool lanes_expected{false};
};

[[nodiscard]] stxlib::u64 checks_now() noexcept { return stxlib::fft::detail::checked_extents().checks; }

[[nodiscard]] std::vector<double> signal64(const usize n) {
    std::vector<double> x(n, 0.0);
    for (usize index = 0; index < n; ++index) x[index] = static_cast<double>((index * 7 + 3) % 17) - 8.0;
    return x;
}

[[nodiscard]] std::vector<float> signal32(const usize n) {
    std::vector<float> x(n, 0.0F);
    for (usize index = 0; index < n; ++index) x[index] = static_cast<float>((index * 5 + 1) % 13) - 6.0F;
    return x;
}

void run64(const usize n, const Combination& combination) {
    OperationResult<Plan64> made =
        PlanAccess::make64(n, combination.mode, combination.level, combination.engines, combination.walk);
    if (!made.succeeded()) return; // a size below the engine's range or a tier this machine lacks
    Plan64 plan = static_cast<OperationResult<Plan64>&&>(made).take_value();
    const std::vector<double> x = signal64(n);
    std::vector<Complex64> spectrum(plan.bins());
    std::vector<double> back(n);
    std::vector<double> magnitudes(n / 2 + 1);
    const stxlib::u64 before = checks_now();
    CHECK(plan.rfft(View<double>(x.data(), n), MutableView<Complex64>(spectrum.data(), spectrum.size())).succeeded());
    CHECK(plan.irfft(View<Complex64>(spectrum.data(), spectrum.size()), MutableView<double>(back.data(), n))
              .succeeded());
    if (combination.mode == Mode::plain) {
        CHECK(plan.magnitude(View<double>(x.data(), n), MutableView<double>(magnitudes.data(), magnitudes.size()))
                  .succeeded());
        std::vector<double> work(plan.work_size());
        const MutableView<double> work_view(work.data(), work.size());
        CHECK(plan.rfft_with_work(View<double>(x.data(), n),
                                  MutableView<Complex64>(spectrum.data(), spectrum.size()), work_view)
                  .succeeded());
        CHECK(plan.irfft_with_work(View<Complex64>(spectrum.data(), spectrum.size()),
                                   MutableView<double>(back.data(), n), work_view)
                  .succeeded());
        CHECK(plan.magnitude_with_work(View<double>(x.data(), n),
                                       MutableView<double>(magnitudes.data(), magnitudes.size()), work_view)
                  .succeeded());
    }
    // Below N = 16 every plain engine runs DIF (no lane helper at the scalar level).
    if (combination.lanes_expected && n >= 16) CHECK(checks_now() > before);
}

void run32(const usize n, const Combination& combination) {
    OperationResult<Plan32> made =
        PlanAccess::make32(n, combination.mode, combination.level, combination.engines, combination.walk);
    if (!made.succeeded()) return;
    Plan32 plan = static_cast<OperationResult<Plan32>&&>(made).take_value();
    const std::vector<float> x = signal32(n);
    std::vector<Complex32> spectrum(plan.bins());
    std::vector<float> back(n);
    std::vector<float> magnitudes(n / 2 + 1);
    const stxlib::u64 before = checks_now();
    CHECK(plan.rfft(View<float>(x.data(), n), MutableView<Complex32>(spectrum.data(), spectrum.size())).succeeded());
    CHECK(plan.irfft(View<Complex32>(spectrum.data(), spectrum.size()), MutableView<float>(back.data(), n))
              .succeeded());
    if (combination.mode == Mode::plain) {
        CHECK(plan.magnitude(View<float>(x.data(), n), MutableView<float>(magnitudes.data(), magnitudes.size()))
                  .succeeded());
        std::vector<float> work(plan.work_size());
        const MutableView<float> work_view(work.data(), work.size());
        CHECK(plan.rfft_with_work(View<float>(x.data(), n), MutableView<Complex32>(spectrum.data(), spectrum.size()),
                                  work_view)
                  .succeeded());
        CHECK(plan.irfft_with_work(View<Complex32>(spectrum.data(), spectrum.size()),
                                   MutableView<float>(back.data(), n), work_view)
                  .succeeded());
        CHECK(plan.magnitude_with_work(View<float>(x.data(), n),
                                       MutableView<float>(magnitudes.data(), magnitudes.size()), work_view)
                  .succeeded());
    }
    // Below N = 16 every plain engine runs DIF (no lane helper at the scalar level).
    if (combination.lanes_expected && n >= 16) CHECK(checks_now() > before);
}

[[nodiscard]] WalkOptions walk_options(const WalkTier tier, const bool straight_line) noexcept {
    WalkOptions options{};
    options.automatic_tier = false;
    options.tier = tier;
    options.straight_line = straight_line;
    return options;
}

// Every size of one combination; `item` numbers the (combination, size)
// pairs across the whole enumeration, and only the shard's own are run.
void run_every_size(const Combination& combination, const usize smallest, const stxlib_tests::Shard& shard,
                    unsigned long long& item, usize& runs) {
    for (usize n = smallest; n <= checked_cap; n <<= 1) {
        const bool owned = shard.owns(item);
        item = item + 1;
        if (!owned) continue;
        run64(n, combination);
        run32(n, combination);
        runs = runs + 1;
    }
}

} // namespace

int main(int argc, char** argv) {
    stxlib_tests::Shard shard;
    if (!stxlib_tests::shard_from_arguments(argc, argv, shard)) {
        std::fprintf(stderr, "usage: stxlib_fft_checked_lanes_tests [--shard K/N]\n");
        return 2;
    }
    unsigned long long item = 0;
    const Level hardware = stxlib::simd::hardware_level();
    const Level levels[3] = {Level::scalar, Level::vector128, Level::avx2_fma};
    const WalkTier tiers[3] = {WalkTier::exact_portable, WalkTier::exact128, WalkTier::fused128};
    const Engine engines[3] = {Engine::dif, Engine::dit, Engine::walk};
    usize runs = 0;
    for (const Level level : levels) {
        if (static_cast<int>(level) > static_cast<int>(hardware)) continue;
        // The shifted mode's BODFT (engines dif, dif).
        Combination shifted{};
        shifted.mode = Mode::shifted;
        shifted.level = level;
        shifted.lanes_expected = false; // BODFT's own intrinsics, checked by ASan
        run_every_size(shifted, 2, shard, item, runs);
        // The shifted walk (from N = 16) at every walk tier, with the gaps
        // and the automatic granule, and without gaps in one sweep a pass.
        for (const WalkTier tier : tiers) {
            if (!stxlib::fft::detail::walk_tier_runs(tier)) continue;
            for (int shape = 0; shape < 2; ++shape) {
                Combination walked{};
                walked.mode = Mode::shifted;
                walked.level = level;
                walked.engines = Engines{.forward = Engine::walk, .inverse = Engine::walk};
                walked.walk = walk_options(tier, false);
                walked.walk.gaps = shape == 0;
                walked.walk.granule = shape == 0 ? stxlib::fft::detail::walk_granule_automatic : 0;
                walked.lanes_expected = true;
                run_every_size(walked, 16, shard, item, runs);
            }
        }
        // The plain mode: every forward and inverse engine pair. A pair with
        // the walk also runs every walk tier this machine runs, with and
        // without the straight-line kernels, the gaps on and off, and three
        // granules (automatic from the cache, every pass one sweep, 64).
        const stxlib::u32 granules[3] = {stxlib::fft::detail::walk_granule_automatic, 0, 64};
        for (const Engine forward : engines) {
            for (const Engine inverse : engines) {
                const bool walks = forward == Engine::walk || inverse == Engine::walk;
                for (const WalkTier tier : tiers) {
                    if (!stxlib::fft::detail::walk_tier_runs(tier)) continue;
                    if (!walks && tier != WalkTier::exact_portable) continue;
                    for (int shape = 0; shape < (walks ? 12 : 1); ++shape) {
                        Combination plain{};
                        plain.mode = Mode::plain;
                        plain.level = level;
                        plain.engines = Engines{.forward = forward, .inverse = inverse};
                        plain.walk = walk_options(tier, shape % 2 == 0);
                        plain.walk.gaps = (shape / 2) % 2 == 0;
                        plain.walk.granule = granules[shape / 4];
                        // The walk and DIT reach the lane helpers at every
                        // level; DIF only through its vector codelets.
                        plain.lanes_expected = forward != Engine::dif || inverse != Engine::dif;
                        run_every_size(plain, 4, shard, item, runs);
                    }
                }
            }
        }
    }
    std::printf("stx_fft checked lanes, shard %llu/%llu: %zu of %llu size runs up to N = %zu, %llu lane accesses "
                "checked\n",
                shard.index, shard.count, runs, item, checked_cap, static_cast<unsigned long long>(checks_now()));
    return stxlib_tests::finish("stx_fft checked lanes");
}
