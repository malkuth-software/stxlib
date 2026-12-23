// The Web Audio backend (Emscripten): an AudioContext on the main runtime
// thread, an AudioWorkletNode whose processor reads and writes rings in
// the module's shared memory, and our device thread (a STXlib Thread, a
// pthread worker) that fills and drains the rings through the engine.
//
// Host facts (the Web Audio API and Media Capture specifications as
// published; Emscripten 7.0.3's em_asm.h; unconfirmed in a browser here):
//   - an AudioContext is made on the window's thread, starts "suspended"
//     until a user gesture lets resume() run, and reports "running",
//     "suspended", "interrupted" (Safari) and "closed" through statechange;
//   - an AudioWorkletProcessor runs on the audio rendering thread in
//     128-frame quanta; with the page cross-origin isolated (which a
//     threaded Emscripten build needs anyway) the module's memory is a
//     SharedArrayBuffer the processor may view, load and store with
//     Atomics, and Atomics.notify there wakes a wasm waiter on the same
//     address (memory.atomic.wait32 is the same agent cluster's futex);
//   - addModule takes a URL; a Blob URL of the processor's source keeps the
//     backend one file;
//   - capture is getUserMedia({audio}) wired through a
//     MediaStreamAudioSourceNode into the same worklet node's input; its
//     permission prompt is asynchronous, so capture frames start later;
//   - setSinkId (Chromium) chooses the output; "sinkchange" fires when it
//     changes.
//
// Every JavaScript body catches what it throws and reports through the
// flags word, so no exception crosses into wasm (early exit,
// decisions/2026-11-15-early-exit-integrity.md).
//
// Ring layout (both directions): four u32 words (head: the reader's
// position, tail: the writer's, flags, spare), then a float ring of a
// power-of-two count. Positions count floats and wrap at 2^32.
//
// Who owns the rings (security audit 2026-12-20, R-006). The page holds
// the rings' addresses: the worklet's views, the flag closures, and the
// continuations of addModule and getUserMedia, which can run after the
// program closed the stream. So once a page context exists the rings
// belong to its page record, not to the backend: close() marks the record
// closed (every closure tests that first and touches nothing after it),
// tells the processor to end (a port message; process() then returns
// false), stops any microphone stream, including one granted late, and
// closes the context. Only when context.close() has settled, after which
// the rendering thread runs no quantum, does the page release the rings
// (stxlib_web_audio_release). close() does not wait for that: nothing
// blocks. A context whose close never settles (a page being torn down)
// keeps its rings: a bounded leak in an ending runtime, chosen over a
// write into released memory, as storage_js_emscripten.cpp chooses for
// its PendingSync.

#include "audio/backend.hpp"

#include "stxlib/memory.hpp"
#include "stxlib/threads.hpp"

#include "core/host_failure.hpp"

#include <new>

#include <emscripten/em_asm.h>
#include <emscripten/em_js.h>
#include <emscripten/em_macros.h>

namespace stxlib::audio::detail {
namespace {
struct PageRings;
void release_rings(PageRings* rings) noexcept;
} // namespace
} // namespace stxlib::audio::detail

// The page's release of a closed stream's rings, called from the
// continuation of context.close() with the block's address (a JavaScript
// number, exact below 2^53), once.
extern "C" __attribute__((visibility("default"), export_name("stxlib_web_audio_release"))) EMSCRIPTEN_KEEPALIVE void
stxlib_web_audio_release(const double block) {
    using stxlib::audio::detail::PageRings;
    stxlib::audio::detail::release_rings(reinterpret_cast<PageRings*>(static_cast<stxlib::uptr>(block)));
}

namespace stxlib::audio::detail {

namespace {

constexpr usize device_thread_stack = 262144;
// The worklet's quantum.
constexpr u32 quantum_frames = 128;

// Flags the page sets (bits of the ring's word 2).
constexpr u32 flag_underflow = 1U << 0U;
constexpr u32 flag_closed = 1U << 1U;
constexpr u32 flag_interrupted = 1U << 2U;
constexpr u32 flag_sink_changed = 1U << 3U;
constexpr u32 flag_capture_ended = 1U << 4U;
constexpr u32 flag_worklet_failed = 1U << 5U;
constexpr u32 flag_ready = 1U << 6U;
constexpr u32 flag_overflow = 1U << 7U;

double address_number(const void* const address) noexcept {
    const double result = static_cast<double>(reinterpret_cast<uptr>(address));
    return result;
}

// One direction's ring in module memory.
struct Ring final {
    AtomicWord words[4];
    Buffer<float> data{};
    u32 mask{0};

    [[nodiscard]] AtomicWord& head() noexcept { return words[0]; }
    [[nodiscard]] AtomicWord& tail() noexcept { return words[1]; }
    [[nodiscard]] AtomicWord& flags() noexcept { return words[2]; }
};

// Both directions' rings, in one block from the library allocator, owned
// by the backend until the page takes them (the header).
struct PageRings final {
    Ring output{};
    Ring input{};
};

PageRings* make_rings() noexcept {
    void* const block = memory::allocate(sizeof(PageRings), alignof(PageRings));
    if (block == nullptr) return nullptr;
    PageRings* const rings = ::new (block) PageRings;
    return rings;
}

void release_rings(PageRings* const rings) noexcept {
    if (rings == nullptr) return;
    rings->~PageRings();
    memory::release(rings);
}

bool allocate_ring(Ring& ring, const usize floats) noexcept {
    usize capacity = 1;
    while (capacity < floats) capacity <<= 1U;
    OperationResult<Buffer<float>> made = Buffer<float>::allocate_zeroed(capacity);
    if (made.failed()) return false;
    ring.data = static_cast<OperationResult<Buffer<float>>&&>(made).take_value();
    ring.mask = static_cast<u32>(capacity - 1U);
    return true;
}

// The page's side. Returns the context's id (above 0), or 0 when the page
// has no Web Audio. The context's rate comes back in `*rate`.
int page_open(Ring& output, Ring& input, const u32 output_channels, const u32 input_channels, const u32 rate,
              u32& granted_rate) noexcept {
    // clang-format off
    // The body runs inside a parenthesised function: EM_ASM is a macro, and a comma outside
    // parentheses (an object or array literal) would split its code into C++ arguments.
    const int id = MAIN_THREAD_EM_ASM_INT({ return (function () {
        try {
            var Context = globalThis.AudioContext || globalThis.webkitAudioContext;
            if (!Context || !globalThis.AudioWorkletNode) return 0;
            var audio = Module.stxlibAudio || (Module.stxlibAudio = { next: 1, contexts: new Map() });
            var context;
            try { context = new Context({ sampleRate: $4, latencyHint: "playback" }); }
            catch (error) { context = new Context({ latencyHint: "playback" }); }
            var id = audio.next++;
            var memory = HEAP8.buffer;
            var record = { context: context, node: null, stream: null, source: null, closed: false,
                           outputWords: $0, outputData: $1, outputMask: $2, outputChannels: $3,
                           inputWords: $5, inputData: $6, inputMask: $7, inputChannels: $8 };
            audio.contexts.set(id, record);
            var flag = function (words, bit) {
                if (record.closed || words === 0) return;
                var view = new Int32Array(memory, words, 4);
                Atomics.or(view, 2, bit);
                Atomics.notify(view, 0);
            };
            var flagBoth = function (bit) { flag(record.outputWords, bit); flag(record.inputWords, bit); };
            context.onstatechange = function () {
                if (record.closed) return;
                if (context.state === "closed") flagBoth(2);
                else if (context.state !== "running") flagBoth(4);
            };
            if ("onsinkchange" in context) context.onsinkchange = function () { flagBoth(8); };
            var source = [
                "class StxlibAudio extends AudioWorkletProcessor {",
                "  constructor(options) {",
                "    super();",
                "    this.done = false;",
                "    var self = this;",
                "    this.port.onmessage = function () { self.done = true; self.out = null; self.inp = null; };",
                "    var o = options.processorOptions;",
                "    this.out = o.outputWords ? { w: new Int32Array(o.memory, o.outputWords, 4),",
                "      f: new Float32Array(o.memory, o.outputData, o.outputMask + 1), m: o.outputMask, c: o.outputChannels } : null;",
                "    this.inp = o.inputWords ? { w: new Int32Array(o.memory, o.inputWords, 4),",
                "      f: new Float32Array(o.memory, o.inputData, o.inputMask + 1), m: o.inputMask, c: o.inputChannels } : null;",
                "  }",
                "  process(inputs, outputs) {",
                "    if (this.done) return false;",
                "    var r = this.out;",
                "    if (r && outputs.length > 0 && outputs[0].length > 0) {",
                "      var out = outputs[0]; var frames = out[0].length;",
                "      var head = Atomics.load(r.w, 0) >>> 0; var tail = Atomics.load(r.w, 1) >>> 0;",
                "      var have = Math.floor(((tail - head) >>> 0) / r.c); var n = Math.min(frames, have);",
                "      for (var c = 0; c < out.length; c++) {",
                "        var from = Math.min(c, r.c - 1); var lane = out[c];",
                "        for (var i = 0; i < n; i++) lane[i] = r.f[(head + i * r.c + from) & r.m];",
                "      }",
                "      if (n < frames) Atomics.or(r.w, 2, 1);",
                "      Atomics.store(r.w, 0, (head + n * r.c) | 0); Atomics.notify(r.w, 0);",
                "    }",
                "    var q = this.inp;",
                "    if (q && inputs.length > 0 && inputs[0].length > 0) {",
                "      var src = inputs[0]; var count = src[0].length;",
                "      var h = Atomics.load(q.w, 0) >>> 0; var t = Atomics.load(q.w, 1) >>> 0;",
                "      var room = Math.floor(((q.m + 1) - ((t - h) >>> 0)) / q.c); var k = Math.min(count, room);",
                "      for (var j = 0; j < k; j++)",
                "        for (var d = 0; d < q.c; d++) q.f[(t + j * q.c + d) & q.m] = src[Math.min(d, src.length - 1)][j];",
                "      if (k < count) Atomics.or(q.w, 2, 128);",
                "      Atomics.store(q.w, 1, (t + k * q.c) | 0); Atomics.notify(q.w, 1);",
                "    }",
                "    return true;",
                "  }",
                "}",
                "registerProcessor('stxlib-audio', StxlibAudio);"
            ].join("\n");
            var url = URL.createObjectURL(new Blob([source], { type: "application/javascript" }));
            context.audioWorklet.addModule(url).then(function () {
                if (record.closed) return;
                try {
                    var node = new AudioWorkletNode(context, "stxlib-audio", {
                        numberOfInputs: record.inputChannels > 0 ? 1 : 0,
                        numberOfOutputs: record.outputChannels > 0 ? 1 : 0,
                        outputChannelCount: record.outputChannels > 0 ? [record.outputChannels] : [],
                        processorOptions: { memory: memory,
                            outputWords: record.outputWords, outputData: record.outputData,
                            outputMask: record.outputMask, outputChannels: record.outputChannels,
                            inputWords: record.inputWords, inputData: record.inputData,
                            inputMask: record.inputMask, inputChannels: record.inputChannels }
                    });
                    node.onprocessorerror = function () { flagBoth(32); };
                    if (record.outputChannels > 0) node.connect(context.destination);
                    record.node = node;
                    if (record.inputChannels > 0 && navigator.mediaDevices) {
                        navigator.mediaDevices.getUserMedia({ audio: true }).then(function (stream) {
                            if (record.closed) {
                                stream.getTracks().forEach(function (track) { track.stop(); });
                                return;
                            }
                            record.stream = stream;
                            try {
                                record.source = context.createMediaStreamSource(stream);
                                record.source.connect(node);
                            } catch (error) { flag(record.inputWords, 16); }
                            stream.getAudioTracks().forEach(function (track) {
                                track.onended = function () { flag(record.inputWords, 16); };
                            });
                        }, function () { flag(record.inputWords, 16); });
                    }
                    flagBoth(64);
                } catch (error) { flagBoth(32); }
            }, function () { flagBoth(32); });
            HEAPU32[($9 >>> 2)] = context.sampleRate >>> 0;
            return id;
        } catch (error) {
            return 0;
        }
    })(); }, address_number(output.words), address_number(output.data.view().data()), output.mask, output_channels, rate,
       address_number(input.words), address_number(input.data.view().data()), input.mask, input_channels,
       address_number(&granted_rate));
    // clang-format on
    return id;
}

void page_resume(const int id) noexcept {
    // clang-format off
    MAIN_THREAD_EM_ASM({
        try {
            var record = Module.stxlibAudio && Module.stxlibAudio.contexts.get($0);
            if (record) record.context.resume().catch(function () {});
        } catch (error) {}
    }, id);
    // clang-format on
}

void page_suspend(const int id) noexcept {
    // clang-format off
    MAIN_THREAD_EM_ASM({
        try {
            var record = Module.stxlibAudio && Module.stxlibAudio.contexts.get($0);
            if (record) record.context.suspend().catch(function () {});
        } catch (error) {}
    }, id);
    // clang-format on
}

// Ends the page's side of a stream and hands it the rings (the header):
// true when the page took them and releases them once its context has
// closed; false when there is no record, and the caller releases them.
bool page_close(const int id, PageRings* const rings) noexcept {
    // clang-format off
    const int taken = MAIN_THREAD_EM_ASM_INT({ return (function () {
        var audio = Module.stxlibAudio;
        var record = audio && audio.contexts.get($0);
        if (!record) return 0;
        audio.contexts.delete($0);
        record.closed = true;
        var released = false;
        var release = function () {
            if (released) return;
            released = true;
            _stxlib_web_audio_release($1);
        };
        try {
            if (record.stream) record.stream.getTracks().forEach(function (track) { track.stop(); });
            if (record.node) {
                record.node.port.postMessage(0);
                record.node.disconnect();
            }
            record.context.onstatechange = null;
            if ("onsinkchange" in record.context) record.context.onsinkchange = null;
        } catch (error) {}
        try {
            record.context.close().then(release, release);
        } catch (error) {
            // close() threw: the context is already closed (no quantum runs),
            // so the rings can go now.
            release();
        }
        return 1;
    })(); }, id, address_number(rings));
    // clang-format on
    return taken != 0;
}

} // namespace

// The worker's class is the browser's; nothing to raise.
void raise_audio_thread_priority(const Duration period) noexcept { static_cast<void>(period); }

class WebAudioBackend final : public DeviceBackend {
public:
    WebAudioBackend() noexcept = default;
    ~WebAudioBackend() override;

    [[nodiscard]] Backend kind() const noexcept override { return Backend::web_audio; }
    [[nodiscard]] OperationStatus open(Engine& engine) noexcept override;
    [[nodiscard]] OperationStatus start() noexcept override;
    [[nodiscard]] OperationStatus stop() noexcept override;
    void close() noexcept override;

private:
    static void run(const StopSignal& stop, void* context) noexcept;
    void fill_output() noexcept;
    void drain_input() noexcept;
    void handle_flags(Ring& ring, Direction direction) noexcept;

    Engine* engine_{nullptr};
    int page_{0};
    // Owned here until close() hands them to the page (the header).
    PageRings* rings_{nullptr};
    u32 output_channels_{0};
    u32 input_channels_{0};
    u32 rate_{0};
    Buffer<Byte> render_bytes_{};
    Buffer<Byte> capture_bytes_{};
    Thread thread_{};
    bool thread_running_{false};
    bool lost_{false};
};

WebAudioBackend::~WebAudioBackend() { close(); }

OperationStatus WebAudioBackend::open(Engine& engine) noexcept {
    engine_ = &engine;
    engine.set_backend(Backend::web_audio);
    output_channels_ = engine.output_channels();
    input_channels_ = engine.input_channels();
    rings_ = make_rings();
    if (rings_ == nullptr) {
        return host_failure::failed(ErrorKind::out_of_memory, "stxlib.audio.web_audio.open", HostCode::none);
    }
    // A ring of twice the buffering at the highest rate we accept.
    const u64 frames = static_cast<u64>(engine.buffering().count_milliseconds()) * maximum_rate / 1000U * 2U;
    if ((output_channels_ != 0 && !allocate_ring(rings_->output, static_cast<usize>(frames) * output_channels_)) ||
        (input_channels_ != 0 && !allocate_ring(rings_->input, static_cast<usize>(frames) * input_channels_))) {
        return host_failure::failed(ErrorKind::out_of_memory, "stxlib.audio.web_audio.open", HostCode::none);
    }
    u32 granted = 0;
    page_ = page_open(rings_->output, rings_->input, output_channels_, input_channels_, engine.rate(), granted);
    if (page_ == 0) return host_failure::failed(ErrorKind::unsupported, "stxlib.audio.web_audio.open", HostCode::none);
    rate_ = granted >= minimum_rate && granted <= maximum_rate ? granted : engine.rate();
    const Duration quantum = Duration::nanoseconds(static_cast<i64>(quantum_frames) * 1000000000LL / rate_);
    if (output_channels_ != 0) {
        DeviceFormat format{};
        format.rate = rate_;
        format.channels = output_channels_;
        format.format = SampleFormat::f32;
        format.period_frames = quantum_frames * 4U;
        // The worklet's quantum in flight; the ring's fill is the inventory,
        // which the engine adds, up to the ring.
        format.latency = quantum;
        format.queue_frames = static_cast<u32>((rings_->output.mask + 1U) / output_channels_);
        const OperationResult<AdmittedFormat> admitted = engine.admit(format);
        const OperationStatus prepared = admitted.failed() ? admitted.status() : engine.prepare_output(*admitted.value());
        if (prepared.failed()) return prepared;
        OperationResult<Buffer<Byte>> made =
            Buffer<Byte>::allocate_zeroed(static_cast<usize>(format.period_frames) * 4U * output_channels_);
        if (made.failed()) return made.status();
        render_bytes_ = static_cast<OperationResult<Buffer<Byte>>&&>(made).take_value();
    }
    if (input_channels_ != 0) {
        DeviceFormat format{};
        format.rate = rate_;
        format.channels = input_channels_;
        format.format = SampleFormat::f32;
        format.period_frames = quantum_frames * 4U;
        format.latency = quantum;
        const OperationResult<AdmittedFormat> admitted = engine.admit(format);
        const OperationStatus prepared = admitted.failed() ? admitted.status() : engine.prepare_input(*admitted.value());
        if (prepared.failed()) return prepared;
        OperationResult<Buffer<Byte>> made =
            Buffer<Byte>::allocate_zeroed(static_cast<usize>(format.period_frames) * 4U * input_channels_);
        if (made.failed()) return made.status();
        capture_bytes_ = static_cast<OperationResult<Buffer<Byte>>&&>(made).take_value();
    }
    return OperationStatus::success();
}

OperationStatus WebAudioBackend::start() noexcept {
    if (page_ == 0) return host_failure::failed(ErrorKind::disposed, "stxlib.audio.web_audio.start", HostCode::none);
    if (!thread_running_) {
        OperationResult<Thread> started = Thread::start(&WebAudioBackend::run, this, device_thread_stack);
        if (started.failed()) return started.status();
        thread_ = static_cast<OperationResult<Thread>&&>(started).take_value();
        thread_running_ = true;
    }
    // A context the page has not let play yet stays suspended until a user
    // gesture; the engine plays into the ring meanwhile.
    page_resume(page_);
    return OperationStatus::success();
}

OperationStatus WebAudioBackend::stop() noexcept {
    if (page_ != 0) page_suspend(page_);
    if (!thread_running_) return OperationStatus::success();
    thread_.request_stop();
    rings_->output.head().notify_all();
    rings_->input.tail().notify_all();
    // stxc-wait: join stop then join: request_stop() and the ring notifications just above end the thread's waits
    static_cast<void>(thread_.join());
    thread_running_ = false;
    return OperationStatus::success();
}

void WebAudioBackend::close() noexcept {
    static_cast<void>(stop());
    // The device thread is joined; from here only the page can still reach
    // the rings, so they go to it, or are released when it has none.
    const bool taken = page_ != 0 && page_close(page_, rings_);
    if (!taken) release_rings(rings_);
    rings_ = nullptr;
    page_ = 0;
    engine_ = nullptr;
}

void WebAudioBackend::handle_flags(Ring& ring, const Direction direction) noexcept {
    Engine& engine = *engine_;
    const u32 flags = ring.flags().exchange(0) & ~flag_ready;
    if (flags == 0) return;
    if ((flags & flag_underflow) != 0) engine.note_output_underflow();
    if ((flags & flag_overflow) != 0) engine.note_input_overflow();
    WebAudioSignal signals[4]{};
    usize count = 0;
    if ((flags & flag_closed) != 0) signals[count++] = WebAudioSignal::context_closed;
    if ((flags & flag_worklet_failed) != 0) signals[count++] = WebAudioSignal::worklet_failed;
    if ((flags & flag_capture_ended) != 0) signals[count++] = WebAudioSignal::capture_ended;
    if ((flags & flag_sink_changed) != 0) signals[count++] = WebAudioSignal::sink_changed;
    for (usize index = 0; index < count; ++index) {
        const Classification classification = classify_web_audio(signals[index]);
        if (classification.kind != Classified::input) continue;
        if (classification.input == MachineInput::backend_failure) {
            engine.record_failure(host_failure::record(ErrorKind::foreign_failure, "stxlib.audio.web_audio.worklet",
                                                       HostCode::none));
        }
        const Transition taken = engine.apply(classification.input, direction);
        // The page plays to whatever sink it has: a default change needs
        // nothing from us but the notice.
        if (taken.action == MachineAction::reroute) engine.rerouted(direction);
        if (taken.action == MachineAction::report_lost || taken.action == MachineAction::report_failure) lost_ = true;
    }
}

void WebAudioBackend::fill_output() noexcept {
    Engine& engine = *engine_;
    Ring& ring = rings_->output;
    const u32 period = quantum_frames * 4U;
    for (;;) {
        const u32 head = ring.head().load(MemoryOrder::acquire);
        const u32 tail = ring.tail().load(MemoryOrder::relaxed);
        const u32 filled = tail - head;
        // Up to the inventory's level, a period at most at a time.
        u32 frames = engine.output_wanted(filled / output_channels_);
        if (frames > period) frames = period;
        const u32 count = frames * output_channels_;
        if (frames == 0 || filled + count > ring.mask + 1U) return;
        DeviceTiming timing{};
        timing.now = IntervalTime::now();
        timing.delay = Duration::nanoseconds(static_cast<i64>(filled / output_channels_) * 1000000000LL / rate_);
        Byte* const bytes = render_bytes_.mutable_view().data();
        engine.render(bytes, frames, timing);
        const float* const samples = reinterpret_cast<const float*>(bytes);
        float* const data = ring.data.mutable_view().data();
        for (u32 index = 0; index < count; ++index) data[(tail + index) & ring.mask] = samples[index];
        ring.tail().store(tail + count, MemoryOrder::release);
    }
}

void WebAudioBackend::drain_input() noexcept {
    Engine& engine = *engine_;
    Ring& ring = rings_->input;
    const u32 period = quantum_frames * 4U;
    for (;;) {
        const u32 tail = ring.tail().load(MemoryOrder::acquire);
        const u32 head = ring.head().load(MemoryOrder::relaxed);
        const u32 held = tail - head;
        if (held < input_channels_) return;
        u32 frames = held / input_channels_;
        if (frames > period) frames = period;
        const u32 floats = frames * input_channels_;
        float* const samples = reinterpret_cast<float*>(capture_bytes_.mutable_view().data());
        const float* const data = ring.data.view().data();
        for (u32 index = 0; index < floats; ++index) samples[index] = data[(head + index) & ring.mask];
        ring.head().store(head + floats, MemoryOrder::release);
        DeviceTiming timing{};
        timing.now = IntervalTime::now();
        engine.capture(capture_bytes_.view().data(), frames, timing);
    }
}

void WebAudioBackend::run(const StopSignal& stop, void* const context) noexcept {
    WebAudioBackend& backend = *static_cast<WebAudioBackend*>(context);
    Engine& engine = *backend.engine_;
    const Duration patience = Duration::milliseconds(20);
    while (!stop.requested() && !backend.lost_) {
        if (backend.input_channels_ != 0) {
            backend.handle_flags(backend.rings_->input, Direction::capture);
            backend.drain_input();
        }
        if (backend.output_channels_ != 0) {
            backend.handle_flags(backend.rings_->output, Direction::playback);
            backend.fill_output();
        }
        engine.deliver_notices();
        // The worklet moves the output ring's head (and the input ring's
        // tail) each quantum and notifies; a flag change notifies too.
        if (backend.output_channels_ != 0) {
            const u32 seen = backend.rings_->output.head().load(MemoryOrder::acquire);
            static_cast<void>(backend.rings_->output.head().wait_for(seen, patience));
        } else {
            const u32 seen = backend.rings_->input.tail().load(MemoryOrder::acquire);
            static_cast<void>(backend.rings_->input.tail().wait_for(seen, patience));
        }
    }
    engine.deliver_notices();
}

OperationResult<Unique<DeviceBackend>> make_web_audio_backend() noexcept {
    OperationResult<Unique<WebAudioBackend>> made = Unique<WebAudioBackend>::make();
    if (made.failed()) {
        const OperationStatus status = made.status();
        return OperationResult<Unique<DeviceBackend>>::failure(*status.error());
    }
    Unique<DeviceBackend> result = static_cast<OperationResult<Unique<WebAudioBackend>>&&>(made).take_value();
    return OperationResult<Unique<DeviceBackend>>::success(static_cast<Unique<DeviceBackend>&&>(result));
}

// The page names devices only after a capture permission
// (enumerateDevices, asynchronous); a page offers its default output and
// input, which is what a stream opens.
OperationStatus list_web_audio_devices(DeviceList& devices) noexcept {
    DeviceInfo output{};
    output.id = DeviceText::of("default");
    output.name = DeviceText::of("Default output");
    output.backend = Backend::web_audio;
    output.direction = Direction::playback;
    output.is_default = true;
    output.channels = maximum_channels;
    devices.append(output);
    DeviceInfo input = output;
    input.name = DeviceText::of("Default input");
    input.direction = Direction::capture;
    devices.append(input);
    return OperationStatus::success();
}

} // namespace stxlib::audio::detail
