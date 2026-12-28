// stxlib::audio's layers (a) and (b) by class, on the null backend: no
// device, no host audio, every host.
//
// Classes of defect each test hunts:
//   - samples: a format whose encoding loses or invents a code (byte order,
//     sign extension, the 24-bit layouts, rounding, clipping, NaN), found
//     by round trips over every code of s16, strided codes of the wider
//     formats with their extremes, and every f32 bit class;
//   - map_channels: a mapping that drops, swaps or mixes wrongly, in place
//     too;
//   - FloatRing: an SPSC ring that loses, repeats or reorders floats under
//     two threads at awkward chunk sizes and many wraps;
//   - the inventory: a policy that does not start at the floor, grow by
//     doubling to the ceiling on underflow, or drain a period at a time when
//     calm (unit), and a stream whose facts and counters do not show it
//     (null backend, stalled and calm);
//   - fixed blocks: a block that is not exactly block_frames, with and
//     without the resampler, playback, duplex and capture-only;
//   - BlockingStream: write and read that do not move every frame, do not
//     time out, or do not fail io_failure once the stream is lost;
//   - duplex drift: the control that does not hold a capture clock skewed
//     by +-400 ppm without overflow or underflow once settled;
//   - Stream::open refusals: a field outside its limits not named, a
//     backend this build lacks not refused unsupported, an unknown device
//     not refused not_found.

#include "audio/inventory.hpp"
#include "audio/null_backend.hpp"
#include "audio/samples.hpp"
#include "audio/stream_access.hpp"

#include "stxlib/audio.hpp"

#include "shard.hpp"
#include "test_support.hpp"
#include "threads_available.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
#include <thread>
#include <vector>

namespace {

using stxlib::Byte;
using stxlib::Duration;
using stxlib::ErrorKind;
using stxlib::i32;
using stxlib::i64;
using stxlib::MutableView;
using stxlib::OperationResult;
using stxlib::u32;
using stxlib::u64;
using stxlib::Unique;
using stxlib::usize;
using stxlib::View;
using stxlib::audio::Backend;
using stxlib::audio::Block;
using stxlib::audio::BlockAnswer;
using stxlib::audio::BlockingStream;
using stxlib::audio::SampleFormat;
using stxlib::audio::Stream;
using stxlib::audio::StreamCallbacks;
using stxlib::audio::StreamConfig;
using stxlib::audio::StreamCounters;
using stxlib::audio::StreamFacts;
using stxlib::audio::StreamState;
using stxlib::audio::detail::decode_samples;
using stxlib::audio::detail::DeviceBackend;
using stxlib::audio::detail::encode_samples;
using stxlib::audio::detail::FloatRing;
using stxlib::audio::detail::Inventory;
using stxlib::audio::detail::map_channels;
using stxlib::audio::detail::NullBackend;
using stxlib::audio::detail::NullDeviceSetup;
using stxlib::audio::detail::NullEvent;
using stxlib::audio::detail::StreamAccess;

const Duration wait_limit = Duration::seconds(20);

// ---- samples ----

u32 bits_of(const float value) {
    u32 bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

// One integer code through decode, then encode: the same bytes, and the
// float the code's exact value.
void integer_round_trip(const SampleFormat format, const u32 bits, const u32 bytes, const i64 code,
                        const bool exact_in_float) {
    Byte in[4]{};
    const u32 word = static_cast<u32>(code);
    for (u32 index = 0; index < bytes; ++index) in[index] = static_cast<Byte>((word >> (8U * index)) & 0xFFU);
    float value = 0.0F;
    decode_samples(format, View<Byte>(in).data(), 1, &value);
    const double expected = static_cast<double>(code) / static_cast<double>(static_cast<i64>(1) << (bits - 1U));
    if (exact_in_float) {
        CHECK(static_cast<double>(value) == expected);
    }
    Byte out[4]{};
    encode_samples(format, &value, 1, MutableView<Byte>(out).data());
    if (exact_in_float) {
        bool same = true;
        for (u32 index = 0; index < bytes; ++index) {
            // s24 in 32: the top byte carries the sign on encode and is
            // ignored on decode.
            if (format == SampleFormat::s24_in_32 && index == 3) continue;
            same = same && out[index] == in[index];
        }
        CHECK(same);
    } else {
        // Not every s32 code is a float: the round trip is stable after one
        // rounding.
        float again = 0.0F;
        decode_samples(format, View<Byte>(out).data(), 1, &again);
        CHECK(again == value);
    }
}

void samples_round_trip() {
    for (i64 code = -32768; code <= 32767; ++code) integer_round_trip(SampleFormat::s16, 16, 2, code, true);
    const i64 top24 = 1LL << 23;
    for (const SampleFormat format : {SampleFormat::s24_packed, SampleFormat::s24_in_32}) {
        const u32 bytes = format == SampleFormat::s24_packed ? 3U : 4U;
        for (i64 code = -top24; code < top24; code += 4093) integer_round_trip(format, 24, bytes, code, true);
        for (const i64 code : {-top24, -top24 + 1, -1LL, 0LL, 1LL, top24 - 1}) {
            integer_round_trip(format, 24, bytes, code, true);
        }
    }
    const i64 top32 = 1LL << 31;
    for (i64 code = -top32; code < top32; code += 1048573) {
        integer_round_trip(SampleFormat::s32, 32, 4, code, (code % 256) == 0);
    }
    for (const i64 code : {-top32, -256LL, 0LL, 256LL, top32 - 256}) integer_round_trip(SampleFormat::s32, 32, 4, code, true);
    // The packed layouts, byte for byte.
    const float positive = static_cast<float>(0x123456) / static_cast<float>(top24);
    Byte packed[3]{};
    encode_samples(SampleFormat::s24_packed, &positive, 1, MutableView<Byte>(packed).data());
    CHECK(packed[0] == 0x56 && packed[1] == 0x34 && packed[2] == 0x12);
    const float minus_one_code = -1.0F / static_cast<float>(top24);
    Byte word[4]{};
    encode_samples(SampleFormat::s24_in_32, &minus_one_code, 1, MutableView<Byte>(word).data());
    CHECK(word[0] == 0xFF && word[1] == 0xFF && word[2] == 0xFF);
    // Clipping, rounding (ties away from zero) and NaN.
    const float specials[5] = {2.0F, -2.0F, std::nanf(""), 0.5F / 32768.0F, -0.5F / 32768.0F};
    Byte s16[10]{};
    encode_samples(SampleFormat::s16, View<float>(specials).data(), 5, MutableView<Byte>(s16).data());
    float back[5]{};
    decode_samples(SampleFormat::s16, View<Byte>(s16).data(), 5, MutableView<float>(back).data());
    CHECK(back[0] == 32767.0F / 32768.0F);
    CHECK(back[1] == -1.0F);
    CHECK(back[2] == 0.0F);
    CHECK(back[3] == 1.0F / 32768.0F);
    CHECK(back[4] == -1.0F / 32768.0F);
    // f32: every bit class through unchanged (signed zero, subnormal, NaN
    // payload, infinities).
    const u32 patterns[7] = {0x00000000U, 0x80000000U, 0x00000001U, 0x7FC01234U, 0x7F800000U, 0xFF800000U, 0x3F800000U};
    for (const u32 pattern : patterns) {
        float value = 0.0F;
        std::memcpy(&value, &pattern, sizeof(value));
        Byte out[4]{};
        encode_samples(SampleFormat::f32, &value, 1, MutableView<Byte>(out).data());
        CHECK(out[0] == (pattern & 0xFFU) && out[3] == (pattern >> 24U));
        float again = 0.0F;
        decode_samples(SampleFormat::f32, View<Byte>(out).data(), 1, &again);
        CHECK(bits_of(again) == pattern);
    }
}

void channels_mapped() {
    const float mono[3] = {0.25F, -0.5F, 1.0F};
    float stereo[6]{};
    map_channels(View<float>(mono).data(), 1, MutableView<float>(stereo).data(), 2, 3);
    CHECK(stereo[0] == 0.25F && stereo[1] == 0.25F && stereo[4] == 1.0F && stereo[5] == 1.0F);
    float folded[3]{};
    const float pairs[6] = {0.25F, 0.75F, -1.0F, 1.0F, 0.5F, 0.5F};
    map_channels(View<float>(pairs).data(), 2, MutableView<float>(folded).data(), 1, 3);
    CHECK(folded[0] == 0.5F && folded[1] == 0.0F && folded[2] == 0.5F);
    // In place, mono to stereo.
    float storage[6] = {0.125F, 0.25F, 0.375F, 0.0F, 0.0F, 0.0F};
    map_channels(MutableView<float>(storage).data(), 1, MutableView<float>(storage).data(), 2, 3);
    CHECK(storage[0] == 0.125F && storage[1] == 0.125F && storage[2] == 0.25F && storage[3] == 0.25F &&
          storage[4] == 0.375F && storage[5] == 0.375F);
    // Same counts: a copy.
    float copy[6]{};
    map_channels(View<float>(pairs).data(), 2, MutableView<float>(copy).data(), 2, 3);
    CHECK(std::memcmp(copy, pairs, sizeof(copy)) == 0);
}

// ---- FloatRing ----

void ring_two_threads() {
    if (stxlib_tests::skipped_without_threads("audio_layers: ring_two_threads")) return;
    FloatRing ring;
    CHECK(ring.allocate(61).succeeded()); // rounded up to 64
    CHECK(ring.capacity() == 64);
    constexpr u32 total = 1U << 20U; // exact in float, many wraps
    std::atomic<bool> producer_done{false};
    std::thread producer([&] {
        u32 next = 0;
        u32 state = 3U;
        float chunk[37];
        while (next < total) {
            state = state * 1664525U + 1013904223U;
            u32 count = 1U + (state >> 8U) % 37U;
            if (count > total - next) count = total - next;
            for (u32 index = 0; index < count; ++index) chunk[index] = static_cast<float>(next + index);
            usize written = 0;
            while (written < count) {
                written += ring.write(chunk + written, count - written);
                if (written < count) std::this_thread::yield();
            }
            next += count;
        }
        producer_done.store(true);
    });
    u32 expected = 0;
    bool ordered = true;
    u32 state = 5U;
    float chunk[41];
    while (expected < total) {
        state = state * 1664525U + 1013904223U;
        const usize want = 1U + (state >> 8U) % 41U;
        const usize got = ring.read(chunk, want);
        for (usize index = 0; index < got; ++index) {
            ordered = ordered && chunk[index] == static_cast<float>(expected);
            ++expected;
        }
        if (got == 0) std::this_thread::yield();
    }
    producer.join();
    CHECK(ordered);
    CHECK(expected == total);
    CHECK(ring.readable() == 0);
    CHECK(producer_done.load());
}

// ---- the inventory ----

void inventory_policy() {
    Inventory inventory;
    inventory.configure(480, 4800, 48000);
    CHECK(inventory.floor() == 960);
    CHECK(inventory.level() == 960);
    CHECK(inventory.ceiling() == 4800);
    inventory.underflow();
    CHECK(inventory.level() == 1920);
    inventory.underflow();
    CHECK(inventory.level() == 3840);
    inventory.underflow();
    CHECK(inventory.level() == 4800);
    inventory.underflow();
    CHECK(inventory.level() == 4800);
    CHECK(inventory.raises() == 3);
    // Calm: nothing for just under 10 s, a period at 10 s, then one every 2 s.
    inventory.elapsed(48000U * 10U - 1U);
    CHECK(inventory.level() == 4800);
    inventory.elapsed(1);
    CHECK(inventory.level() == 4320);
    inventory.elapsed(48000U * 2U - 1U);
    CHECK(inventory.level() == 4320);
    inventory.elapsed(1);
    CHECK(inventory.level() == 3840);
    // An underflow restarts the calm count from the full 10 s.
    inventory.underflow();
    CHECK(inventory.level() == 4800);
    inventory.elapsed(48000U * 2U);
    CHECK(inventory.level() == 4800);
    for (u32 step = 0; step < 100; ++step) inventory.elapsed(48000U * 2U);
    CHECK(inventory.level() == 960);
    CHECK(inventory.lowers() == 2U + 8U);
    // The floor is at least 5 ms; a ceiling below it is raised to it.
    Inventory small;
    small.configure(64, 100, 48000);
    CHECK(small.floor() == 240);
    CHECK(small.ceiling() == 240);
    CHECK(small.level() == 240);
}

// ---- streams on the null backend ----

struct Seen final {
    std::atomic<u64> blocks{0};
    std::atomic<u64> wrong_size{0};
    std::atomic<u64> input_flags{0};
    std::atomic<u32> size{0};
};

BlockAnswer counting(void* const context, const Block& block, const View<float> input,
                     const MutableView<float> output) noexcept {
    Seen& seen = *static_cast<Seen*>(context);
    seen.blocks.fetch_add(1, std::memory_order_relaxed);
    if (block.frames != seen.size.load(std::memory_order_relaxed)) seen.wrong_size.fetch_add(1, std::memory_order_relaxed);
    if (block.input_overflow || block.input_underflow) seen.input_flags.fetch_add(1, std::memory_order_relaxed);
    static_cast<void>(input);
    static_cast<void>(output);
    return BlockAnswer::carry_on;
}

OperationResult<Stream> open_null(const StreamConfig& config, const StreamCallbacks& callbacks,
                                  const NullDeviceSetup& setup) {
    OperationResult<Unique<NullBackend>> made = Unique<NullBackend>::make(setup);
    if (made.failed()) return OperationResult<Stream>::failure(*made.error());
    Unique<DeviceBackend> backend = static_cast<OperationResult<Unique<NullBackend>>&&>(made).take_value();
    return StreamAccess::open_with(config, callbacks, static_cast<Unique<DeviceBackend>&&>(backend));
}

NullBackend& null_of(Stream& stream) { return *static_cast<NullBackend*>(StreamAccess::backend_of(stream)); }

// Waits for `count` more device periods; when they do not come in
// `limit`, says how many did, so a failure tells a device thread that
// crawled from one that stalled.
bool periods_pass(const NullBackend& backend, const u64 count, const Duration limit, const char* const what) {
    const u64 from = backend.periods();
    if (backend.wait_periods(count, limit)) return true;
    const u64 reached = backend.periods() - from;
    std::fprintf(stderr, "%s: %llu of %llu periods in %lld ms\n", what, static_cast<unsigned long long>(reached),
                 static_cast<unsigned long long>(count), static_cast<long long>(limit.count_nanoseconds() / 1000000));
    return false;
}

// Stalls make the queue run dry: each is one underflow and one raise until
// the ceiling; calm then drains it a period at a time to the floor. The
// facts follow the level and the latency is the level's. The stalls run as
// one series on the device's clock: on the unpaced device, a test thread
// late between stalls let ten seconds of device time pass and the level
// step down before the next stall (one lower too many, or a raise more).
void inventory_on_null() {
    StreamConfig config{};
    config.rate = 48000;
    config.output_channels = 2;
    Seen seen{};
    seen.size.store(480);
    const StreamCallbacks callbacks{.context = &seen, .process = &counting};
    NullDeviceSetup setup{};
    setup.paced = false;
    OperationResult<Stream> opened = open_null(config, callbacks, setup);
    CHECK(opened.succeeded());
    if (opened.failed()) return;
    Stream stream = static_cast<OperationResult<Stream>&&>(opened).take_value();
    NullBackend& backend = null_of(stream);
    StreamFacts facts = stream.facts();
    CHECK(facts.output_period_frames == 480);
    CHECK(facts.output_inventory_frames == 960);
    CHECK(facts.output_inventory_ceiling == 4800);
    CHECK(facts.output_latency.count_nanoseconds() == 20000000); // 960 frames at 48 kHz
    // The null device runs on a thread of its own.
    if (stxlib_tests::skipped_without_threads("audio_layers: inventory_on_null: started")) return;
    CHECK(stream.start().succeeded());
    CHECK(periods_pass(backend, 20, wait_limit, "inventory_on_null start"));
    CHECK(stream.counters().output_underflows == 0);
    // Five stalls longer than the largest level, four periods apart: the
    // queue runs dry once each.
    backend.stall_series(12, 5, 4);
    CHECK(periods_pass(backend, 5U * 16U, wait_limit, "inventory_on_null stalls"));
    StreamCounters counters = stream.counters();
    CHECK(counters.output_underflows == 5);
    CHECK(counters.output_inventory_raises == 3); // 1920, 3840, 4800
    // 13 s of calm at most: one period at 10 s, then one every 2 s.
    CHECK(periods_pass(backend, 100U * 30U, wait_limit, "inventory_on_null calm"));
    counters = stream.counters();
    facts = stream.facts();
    CHECK(facts.output_inventory_frames == 960);
    CHECK(counters.output_inventory_lowers == 8);
    CHECK(facts.output_latency.count_nanoseconds() == 20000000);
    CHECK(seen.wrong_size.load() == 0);
    CHECK(stream.stop().succeeded());
}

// Every block is exactly block_frames: through the resampler (44.1 kHz
// program on a 48 kHz device) and without it, playback, duplex and
// capture-only.
void fixed_blocks() {
    struct Case final {
        u32 device_rate;
        u32 output_channels;
        u32 input_channels;
    };
    const Case cases[] = {{48000, 2, 0}, {44100, 2, 0}, {48000, 2, 1}, {44100, 1, 2}, {48000, 0, 2}, {44100, 0, 1}};
    for (const Case& item : cases) {
        StreamConfig config{};
        config.rate = 44100;
        config.output_channels = item.output_channels;
        config.input_channels = item.input_channels;
        config.block_frames = 441;
        Seen seen{};
        seen.size.store(441);
        const StreamCallbacks callbacks{.context = &seen, .process = &counting};
        NullDeviceSetup setup{};
        setup.rate = item.device_rate;
        setup.paced = false;
        OperationResult<Stream> opened = open_null(config, callbacks, setup);
        CHECK(opened.succeeded());
        if (opened.failed()) continue;
        Stream stream = static_cast<OperationResult<Stream>&&>(opened).take_value();
        // The null device runs on a thread of its own.
        if (stxlib_tests::skipped_without_threads("audio_layers: fixed_blocks: started")) return;
        CHECK(stream.start().succeeded());
        CHECK(periods_pass(null_of(stream), 400, wait_limit, "fixed_blocks"));
        CHECK(stream.abort().succeeded());
        CHECK(seen.blocks.load() > 100);
        CHECK(seen.wrong_size.load() == 0);
    }
}

// A capture clock 400 ppm fast or slow of playback: once settled, no
// overflow and no underflow.
//
// Sized so that drift breaks an uncontrolled ring within a few thousand
// periods. Device periods and program blocks of P = 128 frames at 48 kHz,
// 10 ms of buffering: the input ring holds 512 frames (4P, engine.cpp
// prepare_input: 960 floats rounded up to 1024), and the input
// inventory's floor and ceiling are both 256 frames (2P: inventory.cpp
// configure; half the ring). 400 ppm moves the fill 0.0512 frames a
// period. The ring starts at its level (2P) and the output's first pulls
// leave about P: uncontrolled, -400 runs it dry after about 2,500
// periods and, refilled to its level, again about 5,000 later; +400
// fills it from about 2P after the capture to 4P after about 5,000
// periods and then overflows every period. Controlled (engine.cpp
// track_drift: a proportional control on the fill after each capture),
// the fill settles 40 % above or below its level with a time constant of
// 2,000 periods and never reaches either edge. So 3,000 periods settle
// and 5,000 more are watched: an uncontrolled ring breaks at least once
// after the settling, or twice in all, at either skew. Negative control:
// drift_gain = 0 in engine.cpp must make this test fail at both skews.
void duplex_drift() {
    constexpr u32 period = 128;
    for (const i32 skew : {400, -400}) {
        // Each skew is a case (`--shard K/N`).
        if (!stxlib_tests::next_case()) continue;
        StreamConfig config{};
        config.rate = 48000;
        config.output_channels = 2;
        config.input_channels = 2;
        config.block_frames = period;
        config.buffering = Duration::milliseconds(10);
        Seen seen{};
        seen.size.store(period);
        const StreamCallbacks callbacks{.context = &seen, .process = &counting};
        NullDeviceSetup setup{};
        setup.period_frames = period;
        setup.input_skew_ppm = skew;
        setup.paced = false;
        OperationResult<Stream> opened = open_null(config, callbacks, setup);
        CHECK(opened.succeeded());
        if (opened.failed()) continue;
        Stream stream = static_cast<OperationResult<Stream>&&>(opened).take_value();
        NullBackend& backend = null_of(stream);
        CHECK(stream.facts().input_inventory_ceiling == 2 * period);
        // The null device runs on a thread of its own.
        if (stxlib_tests::skipped_without_threads("audio_layers: duplex_drift: started")) return;
        CHECK(stream.start().succeeded());
        CHECK(periods_pass(backend, 3000, Duration::seconds(40), "duplex_drift settling"));
        const StreamCounters settled = stream.counters();
        CHECK(periods_pass(backend, 5000, Duration::seconds(40), "duplex_drift watched"));
        const StreamCounters later = stream.counters();
        CHECK(later.input_overflows == settled.input_overflows);
        CHECK(later.input_underflows == settled.input_underflows);
        CHECK(later.input_overflows + later.input_underflows <= 1);
        CHECK(seen.wrong_size.load() == 0);
        CHECK(stream.abort().succeeded());
    }
}

OperationResult<BlockingStream> open_blocking_null(const StreamConfig& config, const NullDeviceSetup& setup) {
    OperationResult<Unique<NullBackend>> made = Unique<NullBackend>::make(setup);
    if (made.failed()) return OperationResult<BlockingStream>::failure(*made.error());
    Unique<DeviceBackend> backend = static_cast<OperationResult<Unique<NullBackend>>&&>(made).take_value();
    return StreamAccess::open_blocking_with(config, static_cast<Unique<DeviceBackend>&&>(backend));
}

void blocking_streams() {
    // Every write and read waits on the stream's ring until its timeout, and
    // the null device runs on a thread of its own.
    if (stxlib_tests::skipped_without_threads("audio_layers: blocking_streams")) return;
    StreamConfig config{};
    config.rate = 48000;
    config.output_channels = 2;
    config.input_channels = 2;
    NullDeviceSetup setup{};
    setup.default_available = false; // a loss is final
    OperationResult<BlockingStream> opened = open_blocking_null(config, setup);
    CHECK(opened.succeeded());
    if (opened.failed()) return;
    BlockingStream stream = static_cast<OperationResult<BlockingStream>&&>(opened).take_value();
    // Not started: nothing is consumed, so a write fills the inventory's
    // level and times out; a read finds nothing.
    std::vector<float> frames(2U * 24000U, 0.25F);
    OperationResult<usize> wrote = stream.write(View<float>(frames.data(), frames.size()), Duration::milliseconds(30));
    CHECK(wrote.succeeded());
    if (wrote.succeeded()) CHECK(*wrote.value() > 0 && *wrote.value() <= 4800);
    CHECK(stream.writable_frames() == 0);
    std::vector<float> captured(2U * 4800U, 1.0F);
    OperationResult<usize> got = stream.read(MutableView<float>(captured.data(), captured.size()), Duration::milliseconds(30));
    CHECK(got.succeeded());
    if (got.succeeded()) CHECK(*got.value() == 0);
    // Running at the real rate: half a second of frames goes out in about
    // half a second, and the capture side delivers its silence.
    CHECK(stream.start().succeeded());
    OperationResult<usize> wrote_running = stream.write(View<float>(frames.data(), frames.size()), Duration::seconds(5));
    CHECK(wrote_running.succeeded());
    if (wrote_running.succeeded()) CHECK(*wrote_running.value() == 24000);
    OperationResult<usize> got_running =
        stream.read(MutableView<float>(captured.data(), captured.size()), Duration::seconds(5));
    CHECK(got_running.succeeded());
    if (got_running.succeeded()) CHECK(*got_running.value() == 4800);
    bool silent = true;
    for (const float sample : captured) silent = silent && sample == 0.0F;
    CHECK(silent);
    // A loss: write and read fail io_failure.
    NullBackend& backend = *static_cast<NullBackend*>(StreamAccess::backend_of(stream));
    backend.raise(NullEvent::device_lost);
    CHECK(periods_pass(backend, 4, wait_limit, "blocking_streams loss"));
    CHECK(stream.state() == StreamState::lost);
    std::vector<float> drained(2U * 48000U);
    // What was captured before the loss may still be read; then the failure.
    // (An OperationResult is not assignable: each read is its own result.)
    std::optional<ErrorKind> read_failure{};
    for (u32 attempt = 0; attempt < 4; ++attempt) {
        const OperationResult<usize> drain =
            stream.read(MutableView<float>(drained.data(), drained.size()), Duration::milliseconds(10));
        if (drain.failed()) {
            read_failure = (*drain.error()).kind();
            break;
        }
    }
    CHECK(read_failure.has_value());
    if (read_failure.has_value()) CHECK(*read_failure == ErrorKind::io_failure);
    OperationResult<usize> wrote_lost = stream.write(View<float>(frames.data(), 64), Duration::milliseconds(10));
    CHECK(wrote_lost.failed());
    if (wrote_lost.failed()) CHECK((*wrote_lost.error()).kind() == ErrorKind::io_failure);
    CHECK(stream.writable_frames() == 0);
}

bool refused_as(const StreamConfig& config, const ErrorKind kind, const char* const field) {
    const OperationResult<Stream> opened = Stream::open(config, StreamCallbacks{});
    if (!opened.failed()) return false;
    const stxlib::ErrorRecord& record = *opened.error();
    if (record.kind() != kind) return false;
    if (field == nullptr) return true;
    const stxlib::TextView message = record.message();
    return message.count() == std::strlen(field) && std::memcmp(message.data(), field, message.count()) == 0;
}

void open_refusals() {
    StreamConfig base{};
    base.backend = Backend::null;
    StreamConfig config = base;
    config.rate = 8000;
    CHECK(refused_as(config, ErrorKind::invalid_argument, "rate"));
    config = base;
    config.rate = 384000;
    CHECK(refused_as(config, ErrorKind::invalid_argument, "rate"));
    config = base;
    config.output_channels = 3;
    CHECK(refused_as(config, ErrorKind::invalid_argument, "output_channels"));
    config = base;
    config.input_channels = 3;
    CHECK(refused_as(config, ErrorKind::invalid_argument, "input_channels"));
    config = base;
    config.output_channels = 0;
    config.input_channels = 0;
    CHECK(refused_as(config, ErrorKind::invalid_argument, "channels"));
    config = base;
    config.block_frames = stxlib::audio::maximum_block_frames + 1;
    CHECK(refused_as(config, ErrorKind::invalid_argument, "block_frames"));
    config = base;
    config.buffering = Duration::milliseconds(4);
    CHECK(refused_as(config, ErrorKind::invalid_argument, "buffering"));
    config = base;
    config.buffering = Duration::milliseconds(2001);
    CHECK(refused_as(config, ErrorKind::invalid_argument, "buffering"));
    config = base;
    config.output_device = "no such device";
    CHECK(refused_as(config, ErrorKind::not_found, nullptr));
    config = base;
    config.input_channels = 2;
    config.input_device = "no such device";
    CHECK(refused_as(config, ErrorKind::not_found, nullptr));
    // Every backend this build lacks is refused unsupported.
    const Backend all[] = {Backend::pulse, Backend::alsa,   Backend::wasapi, Backend::core_audio,
                           Backend::web_audio, Backend::oss, Backend::haiku};
    for (const Backend backend : all) {
        if (stxlib::audio::backend_built(backend)) continue;
        config = base;
        config.backend = backend;
        CHECK(refused_as(config, ErrorKind::unsupported, nullptr));
    }
    // And the good config opens.
    const OperationResult<Stream> opened = Stream::open(base, StreamCallbacks{});
    CHECK(opened.succeeded());
}

} // namespace

// `--shard K/N` (tests/shard.hpp, cases dealt): each check is a case, and
// each of duplex_drift's skews.
int main(const int argument_count, char** const arguments) {
    if (!stxlib_tests::take_case_shard(argument_count, arguments)) {
        std::fprintf(stderr, "usage: stxlib_audio_layers_tests [--shard K/N]\n");
        return 2;
    }
    if (stxlib_tests::next_case()) samples_round_trip();
    if (stxlib_tests::next_case()) channels_mapped();
    if (stxlib_tests::next_case()) ring_two_threads();
    if (stxlib_tests::next_case()) inventory_policy();
    if (stxlib_tests::next_case()) inventory_on_null();
    if (stxlib_tests::next_case()) fixed_blocks();
    duplex_drift();
    if (stxlib_tests::next_case()) blocking_streams();
    if (stxlib_tests::next_case()) open_refusals();
    stxlib_tests::case_report("stxlib_audio_layers_tests");
    return stxlib_tests::finish("stxlib_audio_layers_tests");
}
