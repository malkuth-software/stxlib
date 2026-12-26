// stxlib::audio's fractional resampler (resampler.hpp): the accepted
// resample3.hpp in STXlib's vocabulary. The design is here; the kernels are
// resampler_kernels.inc, one table per SIMD tier, whose loads and stores
// are exactly the extents resampler_control.h states
// (tests/audio_resampler_extents_tests.cpp records them).

#include "audio/resampler.hpp"

#include "stxlib/math.hpp"
#include "stxlib/view.hpp"

#include <cstring>

namespace stxlib::audio::detail {

namespace {

constexpr double pi = 3.14159265358979323846;

double absolute(const double x) noexcept { return x < 0.0 ? -x : x; }
double larger(const double a, const double b) noexcept { return a > b ? a : b; }

// ---- closed-form filter design (doubles throughout) ----

enum class Design : u8 {
    made = 0,
    refused = 1,       // parameters outside the form's domain
    out_of_memory = 2,
};

bool allocate_doubles(const usize count, Buffer<double>& result) noexcept {
    OperationResult<Buffer<double>> made = Buffer<double>::allocate_zeroed(count);
    if (made.failed()) return false;
    result = static_cast<OperationResult<Buffer<double>>&&>(made).take_value();
    return true;
}

// The half-band of degree n with transition edge `edge` (cycles per
// sample, 0 < edge < 0.25): d/dw of the response is
// U_n((2w^2 - 1 - k^2) / (1 - k^2)), w = cos(omega), k = cos(2 pi edge).
// 4n + 3 taps, centred, odd taps zero except the centre's neighbours.
Design halfband(const i32 n, const double edge, Buffer<double>& taps) noexcept {
    if (n < 1 || n > RS_NMAX || !(edge > 0.0) || !(edge < 0.25)) return Design::refused;
    const double kappa = math::cospi(2.0 * edge);
    const i32 degree = 2 * n + 1;
    const i32 points = 4 * n + 16;
    Buffer<double> samples;
    Buffer<double> series;
    Buffer<double> coefficients;
    if (!allocate_doubles(static_cast<usize>(points), samples) ||
        !allocate_doubles(static_cast<usize>(degree + 2), series) ||
        !allocate_doubles(static_cast<usize>(degree + 1), coefficients) ||
        !allocate_doubles(static_cast<usize>(2 * degree + 1), taps)) {
        return Design::out_of_memory;
    }
    const double sign = (n & 1) != 0 ? -1.0 : 1.0;
    for (i32 j = 0; j < points; ++j) {
        const double w = math::cospi((static_cast<double>(j) + 0.5) / static_cast<double>(points));
        const double x = (2.0 * w * w - 1.0 - kappa * kappa) / (1.0 - kappa * kappa);
        double value = 0.0;
        if (absolute(x) <= 1.0) {
            const double a = math::acos(x);
            const double s = math::sin(a);
            if (s > 1e-12) {
                value = math::sin(static_cast<double>(n + 1) * a) / s;
            } else {
                const double end_sign = (n & 1) != 0 && x < 0.0 ? -1.0 : 1.0;
                value = static_cast<double>(n + 1) * end_sign;
            }
        } else {
            // x < -1 here: the numerator never exceeds 1 - k^2.
            const double b = math::acosh(-x);
            value = sign * math::sinh(static_cast<double>(n + 1) * b) / math::sinh(b);
        }
        samples[static_cast<usize>(j)] = value;
    }
    for (i32 k = 0; k <= 2 * n; ++k) {
        double sum = 0.0;
        for (i32 j = 0; j < points; ++j) {
            const double turns = static_cast<double>(k) * (static_cast<double>(j) + 0.5) / static_cast<double>(points);
            sum += samples[static_cast<usize>(j)] * math::cospi(turns);
        }
        series[static_cast<usize>(k)] = 2.0 * sum / static_cast<double>(points);
    }
    double norm = 0.0;
    for (i32 m = 1; m <= degree; ++m) {
        const double difference = series[static_cast<usize>(m - 1)] - series[static_cast<usize>(m + 1)];
        coefficients[static_cast<usize>(m)] = difference / static_cast<double>(2 * m);
        norm += coefficients[static_cast<usize>(m)];
    }
    norm *= 2.0;
    taps[static_cast<usize>(degree)] = 0.5;
    for (i32 m = 1; m <= degree; m += 2) {
        const double tap = coefficients[static_cast<usize>(m)] / norm / 2.0;
        taps[static_cast<usize>(degree + m)] = tap;
        taps[static_cast<usize>(degree - m)] = tap;
    }
    return Design::made;
}

// The worst stop-band magnitude of a half-band, in dB, over
// [0.5 - edge, 0.5] at 2001 points.
double halfband_stop_db(const Buffer<double>& taps, const double edge) noexcept {
    const i32 length = static_cast<i32>(taps.count());
    const i32 centre = (length - 1) / 2;
    double worst = 0.0;
    for (i32 i = 0; i <= 2000; ++i) {
        const double f = (0.5 - edge) + edge * static_cast<double>(i) / 2000.0;
        double a = taps[static_cast<usize>(centre)];
        for (i32 k = 1; k <= centre; k += 2) {
            a += 2.0 * taps[static_cast<usize>(centre + k)] * math::cospi(2.0 * f * static_cast<double>(k));
        }
        worst = larger(worst, absolute(a));
    }
    const double result = 20.0 * math::log10(worst);
    return result;
}

// The low-pass of degree n with pass edge fp and stop edge fs (cycles per
// sample), no iteration: the half-band of degree n composed with
// w -> beta * w + alpha, which moves its edges and keeps its ripple heights.
// 4n + 3 taps, all non-zero.
Design lowpass(const i32 n, const double fp, const double fs, Buffer<double>& taps) noexcept {
    if (n < 1 || n > RS_NMAX || !(fp > 0.0) || !(fp < fs) || !(fs < 0.5)) return Design::refused;
    const double cp = math::cospi(2.0 * fp);
    const double cs = math::cospi(2.0 * fs);
    const double beta = 1.0 / (1.0 + absolute(cp + cs) / 2.0);
    const double alpha = -beta * (cp + cs) / 2.0;
    const double c = beta * (cp - cs) / 2.0;
    Buffer<double> prototype;
    const Design made = halfband(n, math::acos(c) / (2.0 * pi), prototype);
    if (made != Design::made) return made;
    const i32 degree = 2 * n + 1;
    const i32 points = 2 * degree + 8;
    Buffer<double> moved;
    if (!allocate_doubles(static_cast<usize>(points), moved) ||
        !allocate_doubles(static_cast<usize>(2 * degree + 1), taps)) {
        return Design::out_of_memory;
    }
    for (i32 j = 0; j < points; ++j) {
        // The prototype's cosine series at the moved point (Clenshaw).
        const double x = beta * math::cospi((static_cast<double>(j) + 0.5) / static_cast<double>(points)) + alpha;
        double b1 = 0.0;
        double b2 = 0.0;
        for (i32 k = degree; k >= 1; --k) {
            const double b0 = 2.0 * prototype[static_cast<usize>(degree + k)] + 2.0 * x * b1 - b2;
            b2 = b1;
            b1 = b0;
        }
        moved[static_cast<usize>(j)] = prototype[static_cast<usize>(degree)] + x * b1 - b2;
    }
    for (i32 k = 0; k <= degree; ++k) {
        double sum = 0.0;
        for (i32 j = 0; j < points; ++j) {
            const double turns = static_cast<double>(k) * (static_cast<double>(j) + 0.5) / static_cast<double>(points);
            sum += moved[static_cast<usize>(j)] * math::cospi(turns);
        }
        const double tap = sum / static_cast<double>(points);
        taps[static_cast<usize>(degree + k)] = tap;
        taps[static_cast<usize>(degree - k)] = tap;
    }
    return Design::made;
}

// The worst stop-band magnitude of a low-pass, in dB, over [fs, 0.5] at
// 4001 points.
double lowpass_stop_db(const Buffer<double>& taps, const double fs) noexcept {
    const i32 centre = (static_cast<i32>(taps.count()) - 1) / 2;
    double worst = 0.0;
    for (i32 i = 0; i <= 4000; ++i) {
        const double f = fs + (0.5 - fs) * static_cast<double>(i) / 4000.0;
        double a = taps[static_cast<usize>(centre)];
        for (i32 k = 1; k <= centre; ++k) {
            a += 2.0 * taps[static_cast<usize>(centre + k)] * math::cospi(2.0 * f * static_cast<double>(k));
        }
        worst = larger(worst, absolute(a));
    }
    const double result = 20.0 * math::log10(worst);
    return result;
}

// One candidate of the smallest-degree search: made and meeting the target
// (met), made and short of it or refused (missed), or out of memory.
enum class Candidate : u8 {
    met = 0,
    missed = 1,
    out_of_memory = 2,
};

struct HalfbandTarget final {
    double edge;
    double target_db;
};

struct LowpassTarget final {
    double pass;
    double stop;
    double target_db;
};

Candidate try_degree(const HalfbandTarget& target, const i32 n, Buffer<double>& taps) noexcept {
    const Design made = halfband(n, target.edge, taps);
    if (made == Design::out_of_memory) return Candidate::out_of_memory;
    if (made == Design::refused) return Candidate::missed;
    const bool meets = halfband_stop_db(taps, target.edge) <= target.target_db;
    return meets ? Candidate::met : Candidate::missed;
}

Candidate try_degree(const LowpassTarget& target, const i32 n, Buffer<double>& taps) noexcept {
    const Design made = lowpass(n, target.pass, target.stop, taps);
    if (made == Design::out_of_memory) return Candidate::out_of_memory;
    if (made == Design::refused) return Candidate::missed;
    const bool meets = lowpass_stop_db(taps, target.stop) <= target.target_db;
    return meets ? Candidate::met : Candidate::missed;
}

// The smallest degree that meets the target: double until one does, then
// bisect. Design::refused when no degree up to RS_NMAX does.
template <typename Target>
Design smallest(const Target& target, Buffer<double>& taps) noexcept {
    i32 high = 2;
    for (;;) {
        if (high > RS_NMAX) return Design::refused;
        const Candidate tried = try_degree(target, high, taps);
        if (tried == Candidate::out_of_memory) return Design::out_of_memory;
        if (tried == Candidate::met) break;
        high *= 2;
    }
    i32 low = high / 2; // low fails (or is 1), high meets
    while (high - low > 1) {
        const i32 middle = (low + high) / 2;
        const Candidate tried = try_degree(target, middle, taps);
        if (tried == Candidate::out_of_memory) return Design::out_of_memory;
        if (tried == Candidate::met) {
            high = middle;
        } else {
            low = middle;
        }
    }
    const Candidate final_try = try_degree(target, high, taps);
    if (final_try == Candidate::out_of_memory) return Design::out_of_memory;
    return Design::made;
}

bool allocate_floats(const usize count, Buffer<float>& result) noexcept {
    OperationResult<Buffer<float>> made = Buffer<float>::allocate_zeroed(count);
    if (made.failed()) return false;
    result = static_cast<OperationResult<Buffer<float>>&&>(made).take_value();
    return true;
}

// A tap as the kernels hold it: rounded to float once, and zero below the
// weight floor 2^-60 (resampler_kernels.hpp, the quiet floor).
float tap_of(const double value) noexcept {
    const double floor_value = 8.673617379884035e-19; // 2^-60
    if (absolute(value) < floor_value) return 0.0F;
    return static_cast<float>(value);
}

bool make_up_stage(const Buffer<double>& h, const double gain, UpStage& stage) noexcept {
    const i32 n = (static_cast<i32>(h.count()) - 3) / 4;
    stage.degree = n;
    stage.taps = n + 1;
    if (!allocate_floats(static_cast<usize>(n + 1), stage.even) || !allocate_floats(static_cast<usize>(n), stage.odd)) {
        return false;
    }
    stage.centre = tap_of(gain * h[static_cast<usize>(2 * n + 1)]);
    for (i32 q = 0; q < stage.taps; ++q) stage.even[static_cast<usize>(q)] = tap_of(gain * h[static_cast<usize>(2 * q)]);
    bool full = false;
    for (i32 q = 0; q < n; ++q) {
        const double tap = h[static_cast<usize>(2 * q + 1)];
        stage.odd[static_cast<usize>(q)] = tap_of(gain * tap);
        full = full || absolute(tap) > 1e-14;
    }
    stage.full = full;
    return true;
}

bool make_decimator_stage(const Buffer<double>& h, const double gain, DecimatorStage& stage) noexcept {
    const i32 n = (static_cast<i32>(h.count()) - 3) / 4;
    stage.degree = n;
    stage.far = 2 * n + 1;
    if (!allocate_floats(static_cast<usize>(stage.far + 1), stage.even) ||
        !allocate_floats(static_cast<usize>(stage.far + 1), stage.odd)) {
        return false;
    }
    bool full = false;
    for (i32 q = 0; q <= stage.far; ++q) {
        stage.even[static_cast<usize>(q)] = tap_of(gain * h[static_cast<usize>(2 * q)]);
        const double odd_tap = q != 0 ? h[static_cast<usize>(2 * q - 1)] : 0.0;
        stage.odd[static_cast<usize>(q)] = tap_of(gain * odd_tap);
        // A half-band's odd phase is its centre (q = n + 1) alone.
        if (q != n + 1) full = full || absolute(odd_tap) > 1e-14;
    }
    stage.centre = stage.odd[static_cast<usize>(n + 1)];
    stage.full = full;
    return true;
}

double clamp_step(const double step, const double low, const double high) noexcept {
    if (step < low) return low;
    if (step > high) return high;
    return step;
}

// The read's fraction as the kernel takes it: the top 24 bits, exact in a
// float.
float fraction_of(const u64 fraction) noexcept {
    const float result = static_cast<float>(fraction >> 40U) * (1.0F / 16777216.0F);
    return result;
}

} // namespace

UpTaps UpStage::taps_view() const noexcept {
    UpTaps result{};
    result.even = even.view().data();
    result.odd = odd.view().data();
    result.centre = centre;
    result.degree = degree;
    result.full = full;
    return result;
}

DecimatorTaps DecimatorStage::taps_view() const noexcept {
    DecimatorTaps result{};
    result.even = even.view().data();
    result.odd = odd.view().data();
    result.centre = centre;
    result.degree = degree;
    result.full = full;
    return result;
}

Resampler::Resampler(Resampler&& other) noexcept { *this = static_cast<Resampler&&>(other); }

Resampler& Resampler::operator=(Resampler&& other) noexcept {
    if (this == &other) return *this;
    kernels_ = other.kernels_;
    ready_ = other.ready_;
    down_ = other.down_;
    ended_ = other.ended_;
    channels_ = other.channels_;
    halving_ = other.halving_;
    fifo_count_ = other.fifo_count_;
    for (i32 i = 0; i < maximum_halving_stages; ++i) {
        halving_stages_[i] = static_cast<DecimatorStage&&>(other.halving_stages_[i]);
    }
    for (i32 i = 0; i < 4; ++i) up_stages_[i] = static_cast<UpStage&&>(other.up_stages_[i]);
    down_stage_ = static_cast<DecimatorStage&&>(other.down_stage_);
    delay_in_ = other.delay_in_;
    delay_out_ = other.delay_out_;
    halving_delay_ = other.halving_delay_;
    nominal_ratio_ = other.nominal_ratio_;
    ratio_ = other.ratio_;
    step_low_ = other.step_low_;
    step_high_ = other.step_high_;
    reader_ = other.reader_;
    source_next_ = other.source_next_;
    ratio_fixed_ = other.ratio_fixed_;
    frames_in_ = other.frames_in_;
    for (i32 i = 0; i < maximum_fifos; ++i) {
        fifos_[i] = other.fifos_[i];
        storage_[i] = static_cast<Buffer<float>&&>(other.storage_[i]);
    }
    // The source is left empty: not ready, no FIFOs.
    other.ready_ = false;
    other.fifo_count_ = 0;
    other.channels_ = 0;
    return *this;
}

bool Resampler::add_fifo(const i32 history, const i32 capacity) noexcept {
    rs_fifo& fifo = fifos_[fifo_count_];
    fifo.hist = history;
    fifo.cap = capacity;
    fifo.len = 0;
    // Exactly channels * (hist + cap) floats: the two numbers the proofs
    // use, in frames, no slack.
    const usize floats = static_cast<usize>(channels_) * (static_cast<usize>(history) + static_cast<usize>(capacity));
    if (!allocate_floats(floats, storage_[fifo_count_])) return false;
    ++fifo_count_;
    return true;
}

ResamplerRefusal Resampler::create(const ResamplerConfig& config, Resampler& result) noexcept {
    const ResamplerRefusal refusal = create_at(config, simd::selected_level(), result);
    return refusal;
}

simd::Level Resampler::level() const noexcept {
    if (kernels_ == nullptr) return simd::Level::scalar;
    return (*kernels_).level;
}

ResamplerRefusal Resampler::create_at(const ResamplerConfig& config, const simd::Level tier,
                                      Resampler& result) noexcept {
    const ResamplerRefusal refusal = create_at(config, tier, simd::selected_path(), result);
    return refusal;
}

ResamplerRefusal Resampler::create_at(const ResamplerConfig& config, const simd::Level tier,
                                      const simd::Path path, Resampler& result) noexcept {
    result = Resampler();
    if (config.channels != 1 && config.channels != 2) return ResamplerRefusal::channels;
    const double fin = config.input_rate;
    const double fout = config.output_rate;
    if (!(fin >= 1000.0 && fin <= 768000.0) || !(fout >= 1000.0 && fout <= 768000.0)) return ResamplerRefusal::rate;
    if (!(fin / fout <= 64.0) || !(fout / fin <= 64.0)) return ResamplerRefusal::ratio;
    if (!(config.pass_hz >= 100.0 && config.pass_hz <= 384000.0)) return ResamplerRefusal::pass_band;
    if (!(config.target_db >= -150.0 && config.target_db <= -40.0)) return ResamplerRefusal::target;

    Resampler built;
    built.kernels_ = &resampler_kernels_for(tier, path);
    built.channels_ = config.channels;
    while (built.halving_ < maximum_halving_stages && fin / static_cast<double>(2 << built.halving_) >= fout) {
        ++built.halving_;
    }
    const double middle_rate = fin / static_cast<double>(1 << built.halving_);
    const double band = (fout < middle_rate ? fout : middle_rate) / 2.0;
    const double pass = config.pass_hz < 0.907 * band ? config.pass_hz : 0.907 * band;
    built.down_ = fout < middle_rate;

    Buffer<double> taps;
    for (i32 j = 0; j < built.halving_; ++j) {
        const double rate_j = fin / static_cast<double>(1 << j);
        const LowpassTarget target{pass / rate_j, (rate_j / 2.0 - fout / 2.0) / rate_j, config.target_db};
        const Design made = smallest(target, taps);
        if (made == Design::out_of_memory) return ResamplerRefusal::out_of_memory;
        if (made != Design::made) return ResamplerRefusal::design_out_of_reach;
        DecimatorStage& stage = built.halving_stages_[j];
        if (!make_decimator_stage(taps, 1.0, stage)) return ResamplerRefusal::out_of_memory;
        built.halving_delay_ += static_cast<double>(2 * stage.degree + 1) * static_cast<double>(1 << j);
        if (!built.add_fifo(rs_hist_dec(stage.degree), 512)) return ResamplerRefusal::out_of_memory;
    }
    for (i32 s = 0; s < 4; ++s) {
        Design made = Design::refused;
        if (s == 0) {
            const LowpassTarget target{pass / (2.0 * middle_rate), band / (2.0 * middle_rate), config.target_db};
            made = smallest(target, taps);
        } else {
            const HalfbandTarget target{band / (static_cast<double>(2 << s) * middle_rate), config.target_db};
            made = smallest(target, taps);
        }
        if (made == Design::out_of_memory) return ResamplerRefusal::out_of_memory;
        if (made != Design::made) return ResamplerRefusal::design_out_of_reach;
        UpStage& stage = built.up_stages_[s];
        if (!make_up_stage(taps, 2.0, stage)) return ResamplerRefusal::out_of_memory;
        built.delay_in_ += static_cast<double>(2 * stage.degree + 1) / static_cast<double>(2 << s);
        if (!built.add_fifo(rs_hist_up(stage.degree), 512 << s)) return ResamplerRefusal::out_of_memory;
    }
    // The x16 stream the read consumes.
    if (!built.add_fifo(RS_HIST_READ, 8192)) return ResamplerRefusal::out_of_memory;
    if (built.down_) {
        const HalfbandTarget target{pass / (2.0 * fout), config.target_db};
        const Design made = smallest(target, taps);
        if (made == Design::out_of_memory) return ResamplerRefusal::out_of_memory;
        if (made != Design::made) return ResamplerRefusal::design_out_of_reach;
        if (!make_decimator_stage(taps, 1.0, built.down_stage_)) return ResamplerRefusal::out_of_memory;
        built.delay_out_ = static_cast<double>(2 * built.down_stage_.degree + 1) / 2.0;
        if (!built.add_fifo(rs_hist_dec(built.down_stage_.degree), 8192)) return ResamplerRefusal::out_of_memory;
    }
    // The output.
    if (!built.add_fifo(0, 8192)) return ResamplerRefusal::out_of_memory;

    built.nominal_ratio_ = fin / fout;
    const double step0 = (built.down_ ? 8.0 : 16.0) * built.nominal_ratio_ / static_cast<double>(1 << built.halving_);
    built.step_low_ = step0 / 2.0 < 0.125 ? 0.125 : step0 / 2.0;
    built.step_high_ = 2.0 * step0 > 40.0 ? 40.0 : 2.0 * step0;
    built.ready_ = true;
    static_cast<void>(built.set_ratio(built.nominal_ratio_));
    built.reset();
    result = static_cast<Resampler&&>(built);
    return ResamplerRefusal::none;
}

bool Resampler::set_ratio(const double input_per_output) noexcept {
    if (!ready_ || !(input_per_output > 0.0) || !(input_per_output <= 1.0e6)) return false;
    const double scale = down_ ? 8.0 : 16.0;
    const double step = clamp_step(scale * input_per_output / static_cast<double>(1 << halving_), step_low_, step_high_);
    // step lies in [0.125, 40]: its whole part fits the reader's step_i,
    // and its fraction times 2^64 stays below 2^64 except at rounding up to
    // exactly 2^64, which saturates.
    const i32 whole = static_cast<i32>(step);
    const double fraction = (step - static_cast<double>(whole)) * 18446744073709551616.0;
    reader_.step_i = whole;
    reader_.step_f = fraction >= 18446744073709551615.0 ? u64_max : static_cast<u64>(fraction);
    ratio_ = step * static_cast<double>(1 << halving_) / scale;
    const i64 ratio_q32 = static_cast<i64>(ratio_ * 4294967296.0 + 0.5);
    ratio_fixed_ = static_cast<Fixed128>(ratio_q32) << 32;
    return true;
}

double Resampler::latency_in() const noexcept {
    if (!ready_) return 0.0;
    const double result =
        static_cast<double>(1 << halving_) * delay_in_ + delay_out_ * ratio_ + halving_delay_;
    return result;
}

i32 Resampler::stage_taps(const i32 index) const noexcept {
    if (!ready_ || index < 0) return 0;
    if (index < halving_) return 4 * halving_stages_[index].degree + 3;
    if (index < halving_ + 4) return 4 * up_stages_[index - halving_].degree + 3;
    if (down_ && index == halving_ + 4) return 4 * down_stage_.degree + 3;
    return 0;
}

void Resampler::reset() noexcept {
    if (!ready_) return;
    for (i32 i = 0; i < fifo_count_; ++i) {
        fifos_[i].len = 0;
        const MutableView<float> floats = storage_[i].mutable_view();
        std::memset(floats.data(), 0, floats.count() * sizeof(float));
    }
    reader_.cell = 0;
    reader_.frac = 0;
    frames_in_ = 0;
    ended_ = false;
    const i64 latency_q32 = static_cast<i64>(latency_in() * 4294967296.0 + 0.5);
    source_next_ = -(static_cast<Fixed128>(latency_q32) << 32);
}

float* Resampler::read_pointer(const i32 fifo) noexcept {
    float* const result = storage_[fifo].mutable_view().data() + static_cast<usize>(channels_) *
                                                                    static_cast<usize>(fifos_[fifo].hist);
    return result;
}

float* Resampler::write_pointer(const i32 fifo) noexcept {
    float* const result = read_pointer(fifo) + static_cast<usize>(channels_) * static_cast<usize>(fifos_[fifo].len);
    return result;
}

// The slide after consuming `count` frames: keeps hist + what is left
// (prove_move: a non-negative count that ends inside the storage), in
// whole frames.
void Resampler::consume(const i32 fifo, const i32 count) noexcept {
    if (count == 0) return;
    const usize channels = channels_;
    const usize kept = static_cast<usize>(fifos_[fifo].hist) + static_cast<usize>(fifos_[fifo].len - count);
    float* const base = storage_[fifo].mutable_view().data();
    std::memmove(base, base + channels * static_cast<usize>(count), channels * kept * sizeof(float));
    rs_consume(&fifos_[fifo], count);
}

usize Resampler::process(const float* const in, const usize frames, float* const out, const usize capacity,
                         usize& used) noexcept {
    used = 0;
    if (!ready_ || ended_ || (in == nullptr && frames != 0) || (out == nullptr && capacity != 0)) return 0;
    const usize result = run(in, frames, out, capacity, used, false);
    return result;
}

usize Resampler::flush(float* const out, const usize capacity) noexcept {
    if (!ready_ || ended_ || out == nullptr) return 0;
    usize ignored = 0;
    const usize result = run(nullptr, usize_max, out, capacity, ignored, true);
    return result;
}

bool Resampler::invariant() const noexcept {
    if (!ready_) return true;
    bool ok = rs_reader_ok(&reader_) != 0;
    for (i32 i = 0; i < fifo_count_; ++i) ok = ok && rs_fifo_ok(&fifos_[i]) != 0;
    return ok;
}

usize Resampler::run(const float* const in, const usize frames, float* const out, const usize capacity, usize& used,
                     const bool flushing) noexcept {
    const ResamplerKernels& kernels = *kernels_;
    // The kernel tables' index: one channel or two.
    const usize lane = channels_ - 1U;
    const usize channels = channels_;
    usize done = 0;
    usize wrote = 0;
    bool moved = true;
    while (moved && !ended_) {
        moved = false;
        // Input: as much as fits (prove_io), interleaved as given.
        {
            const i32 n = rs_take(static_cast<uint64_t>(frames - done), rs_free(&fifos_[0]));
            if (n > 0) {
                float* const w = write_pointer(0);
                const usize floats = static_cast<usize>(n) * channels;
                if (flushing) {
                    std::memset(w, 0, floats * sizeof(float));
                } else {
                    std::memcpy(w, in + done * channels, floats * sizeof(float));
                    kernels.quiet(w, floats);
                }
                rs_produce(&fifos_[0], n);
                done += static_cast<usize>(n);
                if (!flushing) frames_in_ += n;
                moved = true;
            }
        }
        i32 i = 0;
        // Halving stages (prove_dec).
        for (i32 j = 0; j < halving_; ++j) {
            const i32 k = rs_dec_count(&fifos_[i], &fifos_[i + 1]);
            if (k > 0) {
                const DecimatorTaps taps = halving_stages_[j].taps_view();
                kernels.decimate[lane](taps, read_pointer(i), k, write_pointer(i + 1));
                consume(i, 2 * k);
                rs_produce(&fifos_[i + 1], k);
                moved = true;
            }
            i = i + 1;
        }
        // The four x2 stages (prove_up).
        for (i32 s = 0; s < 4; ++s) {
            const i32 k = rs_up_count(&fifos_[i], &fifos_[i + 1]);
            if (k > 0) {
                const UpTaps taps = up_stages_[s].taps_view();
                kernels.up[lane](taps, read_pointer(i), k, write_pointer(i + 1));
                consume(i, k);
                rs_produce(&fifos_[i + 1], 2 * k);
                moved = true;
            }
            i = i + 1;
        }
        // The read (prove_read).
        {
            rs_fifo& u = fifos_[i];
            rs_fifo& v = fifos_[i + 1];
            int32_t cells[4];
            uint64_t fractions[4];
            const MutableView<int32_t> cell_view(cells);
            const MutableView<uint64_t> fraction_view(fractions);
            bool any = false;
            while (rs_read_plan(&reader_, &u, &v, cell_view.data(), fraction_view.data()) != 0) {
                float tail[4];
                for (i32 l = 0; l < 4; ++l) tail[l] = fraction_of(fractions[l]);
                kernels.read[lane](read_pointer(i), cell_view.data(), View<float>(tail).data(), write_pointer(i + 1));
                rs_read_advance(&reader_, cell_view.data(), fraction_view.data());
                rs_produce(&v, 4);
                any = true;
            }
            const i32 drop = rs_read_drop(&reader_, &u);
            if (drop > 0) {
                consume(i, drop);
                reader_.cell -= drop;
                moved = true;
            }
            moved = moved || any;
            ++i;
        }
        // The read ran at twice the output rate (prove_dec).
        if (down_) {
            const i32 k = rs_dec_count(&fifos_[i], &fifos_[i + 1]);
            if (k > 0) {
                const DecimatorTaps taps = down_stage_.taps_view();
                kernels.decimate[lane](taps, read_pointer(i), k, write_pointer(i + 1));
                consume(i, 2 * k);
                rs_produce(&fifos_[i + 1], k);
                moved = true;
            }
            ++i;
        }
        // Output: as much as the caller has room for (prove_io).
        {
            i32 m = rs_take(static_cast<uint64_t>(capacity - wrote), fifos_[i].len);
            if (flushing) {
                // Only frames whose source position lies before the last
                // input frame: the rest of the delay is the tail of nothing.
                const Fixed128 end = static_cast<Fixed128>(frames_in_) << 64;
                i32 keep = 0;
                Fixed128 position = source_next_;
                while (keep < m && position < end) {
                    ++keep;
                    position += ratio_fixed_;
                }
                if (keep < m || (m > 0 && position >= end)) {
                    m = keep;
                    ended_ = true;
                }
            }
            if (m > 0) {
                std::memcpy(out + wrote * channels, read_pointer(i), static_cast<usize>(m) * channels * sizeof(float));
                consume(i, m);
                source_next_ += static_cast<Fixed128>(m) * ratio_fixed_;
                wrote += static_cast<usize>(m);
                moved = true;
            }
        }
    }
    used = done;
    return wrote;
}

} // namespace stxlib::audio::detail
