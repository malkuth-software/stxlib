// stxlib::audio's stream state machine against every backend's loss
// signals (src/audio/machine.cpp), and the engine through each loss on the
// null backend (src/audio/null_backend.cpp), which raises the same machine
// inputs a host backend raises.
//
// The class of defect: a device that goes away leaving a stream that still
// says running, still calls the program into a dead device, says nothing,
// says it twice, or can be started again; a default-following stream that
// gives up instead of moving, or moves when it has nowhere to go; a host
// code or signal that should end a stream treated as harmless, or one that
// is harmless ending it. So:
//   - every state crossed with every input, for streams that follow the
//     default and streams pinned to a device: the table's rules hold;
//   - every signal and code of every backend's classifier, fed in every
//     state: losses end the stream (or move it), recoveries leave it, and
//     no classification reaches a state the table does not allow;
//   - the engine on the null backend: device loss, server loss, failure,
//     a move, a default change, a reroute that finds a device and one that
//     does not; after each, whether the program is still called, the
//     notices delivered once each on the device thread, the counters, and
//     that a lost stream refuses to start.
// The engine's cases run the null backend's device thread, so a build without
// threads skips them (tests/threads_available.hpp).

#include "audio/engine.hpp"
#include "audio/machine.hpp"
#include "audio/null_backend.hpp"

#include "test_support.hpp"
#include "threads_available.hpp"

#include <atomic>
#include <initializer_list>

namespace {

using stxlib::Duration;
using stxlib::i32;
using stxlib::MutableView;
using stxlib::u32;
using stxlib::u64;
using stxlib::usize;
using stxlib::View;
using stxlib::audio::Block;
using stxlib::audio::BlockAnswer;
using stxlib::audio::Direction;
using stxlib::audio::NoticeKind;
using stxlib::audio::StreamCallbacks;
using stxlib::audio::StreamConfig;
using stxlib::audio::StreamCounters;
using stxlib::audio::StreamNotice;
using stxlib::audio::StreamState;
using namespace stxlib::audio::detail;

constexpr StreamState states[] = {StreamState::stopped, StreamState::running, StreamState::draining,
                                  StreamState::lost, StreamState::failed};

bool live(const StreamState state) { return !terminal(state); }

// ---- the table ----

void table_rules_hold() {
    for (const StreamState state : states) {
        for (u32 code = 0; code < machine_input_count; ++code) {
            const MachineInput input = static_cast<MachineInput>(code);
            for (const bool follows : {false, true}) {
                const Transition taken = step(state, input, follows);
                // Terminal states never leave, and refuse only a start.
                if (terminal(state)) {
                    CHECK(taken.next == state);
                    CHECK(taken.action == (input == MachineInput::start ? MachineAction::refuse : MachineAction::ignored));
                    continue;
                }
                // The server, a failed reroute: the stream is lost, reported once.
                if (input == MachineInput::server_lost || input == MachineInput::reroute_failed) {
                    CHECK(taken.next == StreamState::lost && taken.action == MachineAction::report_lost);
                }
                if (input == MachineInput::backend_failure) {
                    CHECK(taken.next == StreamState::failed && taken.action == MachineAction::report_failure);
                }
                // A device loss: pinned streams are lost; followers reroute (or,
                // draining, stop: there is nothing left to play).
                if (input == MachineInput::device_lost) {
                    if (!follows) {
                        CHECK(taken.next == StreamState::lost && taken.action == MachineAction::report_lost);
                    } else if (state == StreamState::draining) {
                        CHECK(taken.next == StreamState::stopped && taken.action == MachineAction::stop_device);
                    } else {
                        CHECK(taken.next == state && taken.action == MachineAction::reroute);
                    }
                }
                // A move by the host is reported, the state kept.
                if (input == MachineInput::device_moved) {
                    CHECK(taken.next == state && taken.action == MachineAction::report_changed);
                }
                // A default change concerns only followers, and never a drain.
                if (input == MachineInput::default_changed) {
                    const bool reroutes = follows && state != StreamState::draining;
                    CHECK(taken.next == state);
                    CHECK(taken.action == (reroutes ? MachineAction::reroute : MachineAction::ignored));
                }
                // Reporting a loss means arriving in lost, and only from a live
                // state; arriving in lost means a report.
                CHECK((taken.action == MachineAction::report_lost) == (taken.next == StreamState::lost));
                CHECK((taken.action == MachineAction::report_failure) == (taken.next == StreamState::failed));
                // Only a start or a reroute in place leaves the program called.
                if (calls_program(taken.next) && !calls_program(state)) CHECK(input == MachineInput::start);
            }
        }
    }
    // The program's own answers.
    CHECK(step(StreamState::running, MachineInput::program_drain, false).next == StreamState::draining);
    CHECK(step(StreamState::running, MachineInput::program_abort, false).next == StreamState::stopped);
    CHECK(step(StreamState::draining, MachineInput::drained, false).next == StreamState::stopped);
    CHECK(step(StreamState::draining, MachineInput::start, false).action == MachineAction::refuse);
    CHECK(step(StreamState::stopped, MachineInput::drained, false).action == MachineAction::ignored);
}

// ---- the classifiers ----

// A classification fed in every state lands where the table allows; the
// expected input, when given, is what the classifier said.
void classification_is_sound(const Classification classification) {
    if (classification.kind != Classified::input) return;
    for (const StreamState state : states) {
        for (const bool follows : {false, true}) {
            const Transition taken = step(state, classification.input, follows);
            if (terminal(state)) CHECK(taken.next == state);
            if (live(state) && calls_program(taken.next)) CHECK(calls_program(state));
        }
    }
}

bool is_loss(const Classification classification) {
    return classification.kind == Classified::input && (classification.input == MachineInput::device_lost ||
                                                       classification.input == MachineInput::server_lost);
}

bool is(const Classification classification, const MachineInput input) {
    return classification.kind == Classified::input && classification.input == input;
}

void classifiers_cover_every_signal() {
    // Pulse.
    for (u32 code = 0; code < pulse_signal_count; ++code) {
        classification_is_sound(classify_pulse(static_cast<PulseSignal>(code)));
    }
    CHECK(is(classify_pulse(PulseSignal::socket_ended), MachineInput::server_lost));
    CHECK(is(classify_pulse(PulseSignal::protocol_violation), MachineInput::server_lost));
    CHECK(is(classify_pulse(PulseSignal::stream_killed), MachineInput::device_lost));
    CHECK(is(classify_pulse(PulseSignal::device_removed), MachineInput::device_lost));
    CHECK(is(classify_pulse(PulseSignal::stream_moved), MachineInput::device_moved));
    CHECK(is(classify_pulse(PulseSignal::server_changed), MachineInput::default_changed));
    CHECK(classify_pulse(PulseSignal::stream_suspended).kind == Classified::recover);
    CHECK(classify_pulse(PulseSignal::underflow).kind == Classified::recover);
    CHECK(classify_pulse(PulseSignal::overflow).kind == Classified::recover);
    CHECK(is(classify_pulse(PulseSignal::error_reply), MachineInput::backend_failure));

    // ALSA: every errno the kernel numbers, and the PCM states.
    for (i32 error = 0; error <= 133; ++error) {
        const Classification classification = classify_alsa_errno(error);
        classification_is_sound(classification);
        CHECK((error == 0) == (classification.kind == Classified::none));
    }
    CHECK(is_loss(classify_alsa_errno(linux_errno::enodev)));
    CHECK(is_loss(classify_alsa_errno(linux_errno::ebadfd)));
    CHECK(is_loss(classify_alsa_errno(linux_errno::enxio)));
    CHECK(is_loss(classify_alsa_errno(linux_errno::eio)));
    CHECK(classify_alsa_errno(linux_errno::epipe).kind == Classified::recover);
    CHECK(classify_alsa_errno(linux_errno::estrpipe).kind == Classified::recover);
    CHECK(classify_alsa_errno(linux_errno::eagain).kind == Classified::recover);
    CHECK(classify_alsa_errno(linux_errno::eintr).kind == Classified::recover);
    CHECK(is(classify_alsa_errno(linux_errno::einval), MachineInput::backend_failure));
    for (i32 pcm_state = 0; pcm_state <= 9; ++pcm_state) {
        const Classification classification = classify_alsa_state(pcm_state);
        classification_is_sound(classification);
        CHECK((pcm_state == alsa_state_disconnected) == is_loss(classification));
    }

    // WASAPI: success codes are never failures; every listed code.
    const u32 results[] = {wasapi_code::s_ok,
                           0x00000001U, // S_FALSE
                           0x08890001U, // AUDCLNT_S_BUFFER_EMPTY
                           wasapi_code::device_invalidated,
                           wasapi_code::buffer_too_large,
                           wasapi_code::endpoint_create_failed,
                           wasapi_code::service_not_running,
                           wasapi_code::resources_invalidated,
                           wasapi_code::device_in_use,
                           wasapi_code::not_found,
                           0x80004005U}; // E_FAIL
    for (const u32 result : results) {
        const Classification classification = classify_wasapi_result(result);
        classification_is_sound(classification);
        CHECK(((result & 0x80000000U) == 0) == (classification.kind == Classified::none));
    }
    CHECK(is(classify_wasapi_result(wasapi_code::device_invalidated), MachineInput::device_lost));
    CHECK(is(classify_wasapi_result(wasapi_code::resources_invalidated), MachineInput::device_lost));
    CHECK(is(classify_wasapi_result(wasapi_code::service_not_running), MachineInput::server_lost));
    CHECK(classify_wasapi_result(wasapi_code::buffer_too_large).kind == Classified::recover);
    for (u32 code = 0; code < wasapi_signal_count; ++code) {
        classification_is_sound(classify_wasapi_signal(static_cast<WasapiSignal>(code)));
    }
    CHECK(is(classify_wasapi_signal(WasapiSignal::device_removed), MachineInput::device_lost));
    CHECK(is(classify_wasapi_signal(WasapiSignal::device_state_inactive), MachineInput::device_lost));
    CHECK(is(classify_wasapi_signal(WasapiSignal::default_changed), MachineInput::default_changed));

    // CoreAudio.
    const i32 statuses[] = {core_audio_code::no_error,          core_audio_code::not_running,
                            core_audio_code::bad_device,        core_audio_code::bad_object,
                            core_audio_code::illegal_operation, core_audio_code::instance_invalidated,
                            -50}; // paramErr
    for (const i32 status : statuses) {
        const Classification classification = classify_core_audio_status(status);
        classification_is_sound(classification);
        CHECK((status == 0) == (classification.kind == Classified::none));
    }
    CHECK(is(classify_core_audio_status(core_audio_code::bad_device), MachineInput::device_lost));
    CHECK(is(classify_core_audio_status(core_audio_code::instance_invalidated), MachineInput::device_lost));
    CHECK(is(classify_core_audio_status(core_audio_code::not_running), MachineInput::server_lost));
    for (u32 code = 0; code < core_audio_signal_count; ++code) {
        classification_is_sound(classify_core_audio_signal(static_cast<CoreAudioSignal>(code)));
    }
    CHECK(is(classify_core_audio_signal(CoreAudioSignal::device_not_alive), MachineInput::device_lost));
    CHECK(is(classify_core_audio_signal(CoreAudioSignal::unit_stopped), MachineInput::device_lost));
    CHECK(is(classify_core_audio_signal(CoreAudioSignal::default_changed), MachineInput::default_changed));
    CHECK(is(classify_core_audio_signal(CoreAudioSignal::service_restarted), MachineInput::server_lost));

    // Web Audio.
    for (u32 code = 0; code < web_audio_signal_count; ++code) {
        classification_is_sound(classify_web_audio(static_cast<WebAudioSignal>(code)));
    }
    CHECK(is(classify_web_audio(WebAudioSignal::context_closed), MachineInput::server_lost));
    CHECK(classify_web_audio(WebAudioSignal::context_interrupted).kind == Classified::recover);
    CHECK(is(classify_web_audio(WebAudioSignal::sink_changed), MachineInput::default_changed));
    CHECK(is(classify_web_audio(WebAudioSignal::capture_ended), MachineInput::device_lost));
    CHECK(is(classify_web_audio(WebAudioSignal::worklet_failed), MachineInput::backend_failure));

    // OSS: every errno FreeBSD numbers.
    for (i32 error = 0; error <= 97; ++error) {
        const Classification classification = classify_oss_errno(error);
        classification_is_sound(classification);
        CHECK((error == 0) == (classification.kind == Classified::none));
    }
    CHECK(is_loss(classify_oss_errno(freebsd_errno::enxio)));
    CHECK(is_loss(classify_oss_errno(freebsd_errno::enodev)));
    CHECK(is_loss(classify_oss_errno(freebsd_errno::eio)));
    CHECK(is_loss(classify_oss_errno(freebsd_errno::ebadf)));
    CHECK(classify_oss_errno(freebsd_errno::eagain).kind == Classified::recover);

    // Haiku.
    for (u32 code = 0; code < haiku_signal_count; ++code) {
        classification_is_sound(classify_haiku(static_cast<HaikuSignal>(code)));
    }
    CHECK(is(classify_haiku(HaikuSignal::server_quit), MachineInput::server_lost));
    CHECK(is(classify_haiku(HaikuSignal::node_stopped), MachineInput::device_lost));
    CHECK(is(classify_haiku(HaikuSignal::default_changed), MachineInput::default_changed));
}

// ---- the engine on the null backend ----

struct Observed final {
    std::atomic<u64> blocks{0};
    std::atomic<u32> lost{0};
    std::atomic<u32> server{0};
    std::atomic<u32> changed{0};
    std::atomic<u32> states{0};
    std::atomic<u32> last_state{0};
};

BlockAnswer process(void* const context, const Block& block, const View<float> input,
                    const MutableView<float> output) noexcept {
    Observed& observed = *static_cast<Observed*>(context);
    static_cast<void>(block);
    static_cast<void>(input);
    for (usize index = 0; index < output.count(); ++index) output[index] = 0.0F;
    observed.blocks.fetch_add(1, std::memory_order_relaxed);
    return BlockAnswer::carry_on;
}

void changed(void* const context, const StreamNotice& notice) noexcept {
    Observed& observed = *static_cast<Observed*>(context);
    switch (notice.kind) {
    case NoticeKind::device_lost:
        observed.lost.fetch_add(1, std::memory_order_relaxed);
        break;
    case NoticeKind::server_lost:
        observed.server.fetch_add(1, std::memory_order_relaxed);
        break;
    case NoticeKind::device_changed:
        observed.changed.fetch_add(1, std::memory_order_relaxed);
        break;
    case NoticeKind::state_changed:
        observed.states.fetch_add(1, std::memory_order_relaxed);
        break;
    }
    observed.last_state.store(static_cast<u32>(notice.state), std::memory_order_relaxed);
}

const Duration wait_limit = Duration::seconds(5);

struct Rig final {
    Observed observed;
    Engine engine;
    NullBackend backend;

    Rig(const bool follows, const bool available, const bool duplex)
        : backend(NullDeviceSetup{.rate = 48000, .period_frames = 96, .default_available = available}) {
        StreamConfig config{};
        config.rate = 48000;
        config.output_channels = 2;
        config.input_channels = duplex ? 2U : 0U;
        if (!follows) {
            config.output_device = "null";
            config.input_device = "null";
        }
        const StreamCallbacks callbacks{.context = &observed, .process = &process, .changed = &changed};
        CHECK(engine.configure(config, callbacks).succeeded());
        CHECK(backend.open(engine).succeeded());
    }
    ~Rig() { backend.close(); }

    bool start() {
        const Transition taken = engine.apply(MachineInput::start, Direction::playback);
        if (taken.action != MachineAction::start_device) return false;
        return backend.start().succeeded();
    }
};

// The event reaches the machine at the next period; two more deliver.
void settle(Rig& rig) { CHECK(rig.backend.wait_periods(4, wait_limit)); }

// A loss on a pinned device: the program is no longer called, the stream
// is lost, the notice arrives once, a start is refused.
void loss_ends_the_stream(const NullEvent event, const bool duplex) {
    if (stxlib_tests::skipped_without_threads("audio_machine: loss_ends_the_stream")) return;
    Rig rig(false, true, duplex);
    CHECK(rig.start());
    settle(rig);
    CHECK(rig.observed.blocks.load() > 0);
    rig.backend.raise(event);
    settle(rig);
    const StreamState expected = event == NullEvent::failure ? StreamState::failed : StreamState::lost;
    CHECK(rig.engine.state() == expected);
    const u64 blocks = rig.observed.blocks.load();
    settle(rig);
    CHECK(rig.observed.blocks.load() == blocks);
    const u32 lost = rig.observed.lost.load();
    const u32 server = rig.observed.server.load();
    if (event == NullEvent::device_lost) CHECK(lost == 1 && server == 0);
    if (event == NullEvent::server_lost) CHECK(server == 1 && lost == 0);
    if (event == NullEvent::failure) {
        CHECK(lost == 0 && server == 0);
        CHECK(rig.engine.failure() != nullptr);
    }
    CHECK(rig.observed.last_state.load() == static_cast<u32>(expected));
    const StreamCounters counters = rig.engine.counters();
    CHECK(counters.device_losses == (event == NullEvent::failure ? 0U : 1U));
    // The stream stays where it is: a second loss says nothing, a start is
    // refused.
    rig.backend.raise(event);
    settle(rig);
    CHECK(rig.observed.lost.load() == lost && rig.observed.server.load() == server);
    CHECK(rig.engine.apply(MachineInput::start, Direction::playback).action == MachineAction::refuse);
    CHECK(rig.engine.state() == expected);
}

// A follower whose device goes: moved to the default when there is one,
// lost when there is none.
void follower_reroutes(const bool available) {
    if (stxlib_tests::skipped_without_threads("audio_machine: follower_reroutes")) return;
    Rig rig(true, available, false);
    CHECK(rig.start());
    settle(rig);
    rig.backend.raise(NullEvent::device_lost);
    settle(rig);
    if (available) {
        CHECK(rig.engine.state() == StreamState::running);
        CHECK(rig.backend.reroutes() == 1);
        CHECK(rig.observed.changed.load() == 1 && rig.observed.lost.load() == 0);
        const u64 blocks = rig.observed.blocks.load();
        settle(rig);
        CHECK(rig.observed.blocks.load() > blocks);
        CHECK(rig.engine.counters().device_changes == 1);
    } else {
        CHECK(rig.engine.state() == StreamState::lost);
        CHECK(rig.backend.reroutes() == 0);
        CHECK(rig.observed.lost.load() == 1 && rig.observed.changed.load() == 0);
        const u64 blocks = rig.observed.blocks.load();
        settle(rig);
        CHECK(rig.observed.blocks.load() == blocks);
    }
}

// A default change moves a follower and leaves a pinned stream alone; a
// move by the host is reported either way.
void default_change_and_move(const bool follows) {
    if (stxlib_tests::skipped_without_threads("audio_machine: default_change_and_move")) return;
    Rig rig(follows, true, false);
    CHECK(rig.start());
    settle(rig);
    rig.backend.raise(NullEvent::default_changed);
    settle(rig);
    CHECK(rig.engine.state() == StreamState::running);
    CHECK(rig.observed.changed.load() == (follows ? 1U : 0U));
    CHECK(rig.backend.reroutes() == (follows ? 1U : 0U));
    rig.backend.raise(NullEvent::moved);
    settle(rig);
    CHECK(rig.engine.state() == StreamState::running);
    CHECK(rig.observed.changed.load() == (follows ? 2U : 1U));
    const u64 blocks = rig.observed.blocks.load();
    settle(rig);
    CHECK(rig.observed.blocks.load() > blocks);
}

// A loss while stopped: nothing is called, the stream is lost (pinned) or
// stays stopped and moves (follower).
void loss_while_stopped(const bool follows) {
    if (stxlib_tests::skipped_without_threads("audio_machine: loss_while_stopped")) return;
    Rig rig(follows, true, false);
    CHECK(rig.backend.start().succeeded()); // the device thread runs; the stream is stopped
    settle(rig);
    rig.backend.raise(NullEvent::device_lost);
    settle(rig);
    CHECK(rig.observed.blocks.load() == 0);
    if (follows) {
        CHECK(rig.engine.state() == StreamState::stopped);
        CHECK(rig.observed.changed.load() == 1);
    } else {
        CHECK(rig.engine.state() == StreamState::lost);
        CHECK(rig.observed.lost.load() == 1);
    }
}

} // namespace

int main() {
    table_rules_hold();
    classifiers_cover_every_signal();
    loss_ends_the_stream(NullEvent::device_lost, false);
    loss_ends_the_stream(NullEvent::server_lost, false);
    loss_ends_the_stream(NullEvent::failure, false);
    loss_ends_the_stream(NullEvent::device_lost, true);
    loss_ends_the_stream(NullEvent::server_lost, true);
    follower_reroutes(true);
    follower_reroutes(false);
    default_change_and_move(true);
    default_change_and_move(false);
    loss_while_stopped(true);
    loss_while_stopped(false);
    return stxlib_tests::finish("stxlib_audio_machine_tests");
}
