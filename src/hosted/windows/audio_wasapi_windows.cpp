// The WASAPI backend: shared mode, event driven, one IAudioClient per
// direction, both served by one STXlib Thread (the device thread).
//
// Host facts (Microsoft Learn: "Core Audio APIs", IAudioClient::Initialize,
// IMMNotificationClient, "Stream Routing", "Exclusive-Mode Streams" for what
// we do not do; miniaudio 0.11 (MIT-0) used the same calls, the derivation
// PROVENANCE.md records):
//   - COM objects are made and used on the device thread, which joins the
//     multithreaded apartment (CoInitializeEx with COINIT_MULTITHREADED);
//   - an endpoint is IMMDevice, its stable identity the string GetId gives,
//     its name PKEY_Device_FriendlyName; the defaults are eConsole's;
//   - shared mode plays at the engine's mix format rate; we ask for float
//     at that rate with our channel count and AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
//     so the audio engine maps channels and our resampler meets the
//     program's rate;
//   - with AUDCLNT_STREAMFLAGS_EVENTCALLBACK the event is set each device
//     period; GetCurrentPadding says how much of the buffer is queued (we
//     keep the inventory's level of it, engine.hpp); shared mode reports
//     no underrun, so an empty queue after the first fill counts as one;
//   - AUDCLNT_E_DEVICE_INVALIDATED from any call means the endpoint is
//     gone (unplugged, disabled, its format changed); IMMNotificationClient
//     reports default changes and removals on a system thread, which only
//     sets a flag and the wake event here;
//   - MMCSS ("Pro Audio", avrt) raises the device thread's class.
//
// Who owns what (security audit 2026-12-20, R-050). Everything the device
// thread touches is a WasapiDevice in its own block from the library
// allocator, held by two references, the owner's (WasapiBackend) and the
// thread's; the last one out destroys it. The thread copies what it needs
// of the engine's configuration before it starts (DeviceSetup), so its
// open phase never reads the engine. After the go it calls the engine
// only inside the gate (gate_: 0 free, 1 the device thread in a pass, 2
// closed), which close() shuts before the engine can go. Commands carry a
// sequence number, so an answer is to the command asked, and a start that
// timed out is withdrawn if the thread has not taken it.
//   - start and stop wait for the thread's answer within command_limit;
//     stop's timeout is a failure (the callback may still run), not a
//     silent return.
//   - close shuts the gate, waiting at most close_limit for a pass in
//     progress, then waits at most close_limit for the thread to end and
//     joins it, or abandons it: an abandoned thread holds its own
//     reference and never enters the engine again, so the owner returns.
//     The one wait close cannot bound is a pass that is inside the
//     program's own callback (the engine is never released under it):
//     a callback must return, and close waits for the one in progress
//     (StreamCallbacks, audio.hpp).
//
// STXlib's own Windows API headers (src/hosted/windows/api/) do not carry
// mmdeviceapi.h and audioclient.h; the few interfaces we call are declared
// below in vtable order (Learn's interface pages list the methods in that
// order), with their IIDs.

#include "audio/backend.hpp"

#include "stxlib/memory.hpp"
#include "stxlib/text.hpp"
#include "stxlib/threads.hpp"

#include "core/host_failure.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <new>

#include <windows.h>

#include <avrt.h>
#include <combaseapi.h>

namespace stxlib::audio::detail {

namespace {

// ---- the interfaces, in vtable order ----

struct PropertyKey final {
    GUID format;
    DWORD id;
};

// PROPVARIANT's layout for the one case we read (VT_LPWSTR): 24 bytes on
// 64-bit Windows.
struct Variant final {
    unsigned short type;
    unsigned short reserved[3];
    void* value;
    void* padding;
};
static_assert(sizeof(Variant) == 24, "PROPVARIANT is 24 bytes on 64-bit Windows");
constexpr unsigned short variant_wide_text = 31; // VT_LPWSTR

struct DevicePropertyStore : public IUnknown {
    virtual HRESULT __stdcall GetCount(DWORD* count) = 0;
    virtual HRESULT __stdcall GetAt(DWORD index, PropertyKey* key) = 0;
    virtual HRESULT __stdcall GetValue(const PropertyKey& key, Variant* value) = 0;
    virtual HRESULT __stdcall SetValue(const PropertyKey& key, const Variant& value) = 0;
    virtual HRESULT __stdcall Commit() = 0;
};

struct Endpoint : public IUnknown {
    virtual HRESULT __stdcall Activate(const GUID& interface_id, DWORD context, Variant* parameters,
                                       void** result) = 0;
    virtual HRESULT __stdcall OpenPropertyStore(DWORD access, DevicePropertyStore** store) = 0;
    virtual HRESULT __stdcall GetId(wchar_t** id) = 0;
    virtual HRESULT __stdcall GetState(DWORD* state) = 0;
};

struct EndpointCollection : public IUnknown {
    virtual HRESULT __stdcall GetCount(UINT* count) = 0;
    virtual HRESULT __stdcall Item(UINT index, Endpoint** device) = 0;
};

struct EndpointNotifications : public IUnknown {
    virtual HRESULT __stdcall OnDeviceStateChanged(const wchar_t* id, DWORD state) = 0;
    virtual HRESULT __stdcall OnDeviceAdded(const wchar_t* id) = 0;
    virtual HRESULT __stdcall OnDeviceRemoved(const wchar_t* id) = 0;
    virtual HRESULT __stdcall OnDefaultDeviceChanged(int flow, int role, const wchar_t* id) = 0;
    virtual HRESULT __stdcall OnPropertyValueChanged(const wchar_t* id, PropertyKey key) = 0;
};

struct EndpointEnumerator : public IUnknown {
    virtual HRESULT __stdcall EnumAudioEndpoints(int flow, DWORD mask, EndpointCollection** devices) = 0;
    virtual HRESULT __stdcall GetDefaultAudioEndpoint(int flow, int role, Endpoint** device) = 0;
    virtual HRESULT __stdcall GetDevice(const wchar_t* id, Endpoint** device) = 0;
    virtual HRESULT __stdcall RegisterEndpointNotificationCallback(EndpointNotifications* client) = 0;
    virtual HRESULT __stdcall UnregisterEndpointNotificationCallback(EndpointNotifications* client) = 0;
};

struct AudioClient : public IUnknown {
    virtual HRESULT __stdcall Initialize(int share_mode, DWORD flags, LONGLONG buffer_duration, LONGLONG periodicity,
                                         const WAVEFORMATEX* format, const GUID* session) = 0;
    virtual HRESULT __stdcall GetBufferSize(UINT32* frames) = 0;
    virtual HRESULT __stdcall GetStreamLatency(LONGLONG* latency) = 0;
    virtual HRESULT __stdcall GetCurrentPadding(UINT32* frames) = 0;
    virtual HRESULT __stdcall IsFormatSupported(int share_mode, const WAVEFORMATEX* format,
                                                WAVEFORMATEX** closest) = 0;
    virtual HRESULT __stdcall GetMixFormat(WAVEFORMATEX** format) = 0;
    virtual HRESULT __stdcall GetDevicePeriod(LONGLONG* shared_period, LONGLONG* minimum_period) = 0;
    virtual HRESULT __stdcall Start() = 0;
    virtual HRESULT __stdcall Stop() = 0;
    virtual HRESULT __stdcall Reset() = 0;
    virtual HRESULT __stdcall SetEventHandle(HANDLE event) = 0;
    virtual HRESULT __stdcall GetService(const GUID& interface_id, void** service) = 0;
};

struct RenderClient : public IUnknown {
    virtual HRESULT __stdcall GetBuffer(UINT32 frames, BYTE** data) = 0;
    virtual HRESULT __stdcall ReleaseBuffer(UINT32 frames, DWORD flags) = 0;
};

struct CaptureClient : public IUnknown {
    virtual HRESULT __stdcall GetBuffer(BYTE** data, UINT32* frames, DWORD* flags, UINT64* device_position,
                                        UINT64* counter_position) = 0;
    virtual HRESULT __stdcall ReleaseBuffer(UINT32 frames) = 0;
    virtual HRESULT __stdcall GetNextPacketSize(UINT32* frames) = 0;
};

constexpr GUID clsid_device_enumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
constexpr GUID iid_device_enumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
constexpr GUID iid_notification_client = {0x7991EEC9, 0x7E89, 0x4D85, {0x83, 0x90, 0x6C, 0x70, 0x3C, 0xEC, 0x60, 0xC0}};
constexpr GUID iid_unknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID iid_audio_client = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
constexpr GUID iid_render_client = {0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};
constexpr GUID iid_capture_client = {0xC8ADBD64, 0xE71E, 0x48A0, {0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17}};
constexpr GUID subtype_float = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
constexpr PropertyKey key_friendly_name = {{0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}},
                                           14};

constexpr int flow_render = 0;  // eRender
constexpr int flow_capture = 1; // eCapture
constexpr int role_console = 0; // eConsole
constexpr DWORD state_active = 0x00000001;          // DEVICE_STATE_ACTIVE
constexpr DWORD context_all = 0x17;                 // CLSCTX_ALL
constexpr DWORD storage_read = 0x00000000;          // STGM_READ
constexpr int share_shared = 0;                     // AUDCLNT_SHAREMODE_SHARED
constexpr DWORD flag_event_callback = 0x00040000;   // AUDCLNT_STREAMFLAGS_EVENTCALLBACK
constexpr DWORD flag_autoconvert = 0x80000000;      // AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
constexpr DWORD flag_src_quality = 0x08000000;      // AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
constexpr DWORD buffer_silent = 0x00000002;         // AUDCLNT_BUFFERFLAGS_SILENT
constexpr HRESULT buffer_empty = 0x08890001;        // AUDCLNT_S_BUFFER_EMPTY
constexpr HRESULT changed_mode = static_cast<HRESULT>(0x80010106); // RPC_E_CHANGED_MODE
constexpr WORD format_extensible = 0xFFFE;          // WAVE_FORMAT_EXTENSIBLE
constexpr DWORD speaker_front_left = 0x1;
constexpr DWORD speaker_front_right = 0x2;
constexpr DWORD speaker_front_center = 0x4;


constexpr usize device_thread_stack = 262144;
constexpr Duration open_limit = Duration::seconds(5);
constexpr Duration command_limit = Duration::seconds(2);
constexpr Duration close_limit = Duration::seconds(2);
// The gate (the header).
constexpr u32 gate_free = 0;
constexpr u32 gate_in_pass = 1;
constexpr u32 gate_closed = 2;
// Commands, in the low two bits of command_ and done_; the sequence above.
constexpr u32 command_start = 1;
constexpr u32 command_stop = 2;
constexpr u32 command_mask = 3;

template <typename Interface>
void release(Interface*& object) noexcept {
    if (object != nullptr) static_cast<void>((*object).Release());
    object = nullptr;
}

bool same_guid(const GUID& left, const GUID& right) noexcept { return __builtin_memcmp(&left, &right, sizeof(GUID)) == 0; }

// UTF-16 to DeviceText through UTF-8, cut at the capacity.
DeviceText text_of_wide(const wchar_t* const wide) noexcept {
    if (wide == nullptr) return DeviceText();
    char bytes[device_text_capacity * 3 + 4]{};
    const int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, bytes, sizeof(bytes) - 1,
                                          nullptr, nullptr);
    if (count <= 1) return DeviceText();
    const OperationResult<TextView> checked = validate_utf8(bytes, static_cast<usize>(count - 1));
    if (checked.failed()) return DeviceText();
    return DeviceText::of(*checked.value());
}

OperationStatus hresult_failure(const HRESULT result, const Operation operation) noexcept {
    const ForeignCode code = ForeignCode::of(ForeignFamily::windows_hresult, static_cast<i64>(static_cast<u32>(result)));
    const Classification classification = classify_wasapi_result(static_cast<u32>(result));
    if (static_cast<u32>(result) == wasapi_code::device_in_use) {
        return host_failure::failed(ErrorKind::limit_exceeded, operation, HostCode::busy, code);
    }
    if (classification.kind == Classified::input && classification.input == MachineInput::device_lost) {
        return host_failure::failed(ErrorKind::not_found, operation, HostCode::none, code);
    }
    if (static_cast<u32>(result) == 0x80070005U) { // E_ACCESSDENIED
        return host_failure::failed(ErrorKind::permission_denied, operation, HostCode::none, code);
    }
    return host_failure::failed(ErrorKind::foreign_failure, operation, HostCode::none, code);
}

// One direction's client.
struct Side final {
    Direction direction{Direction::playback};
    Endpoint* device{nullptr};
    AudioClient* client{nullptr};
    RenderClient* render{nullptr};
    CaptureClient* capture{nullptr};
    HANDLE event{nullptr};
    UINT32 buffer_frames{0};
    DeviceFormat format{};
    u32 frame_bytes{0};
    Buffer<Byte> silence{};
    bool running{false};
    // Playback: filled once; found empty since (one underflow per spell).
    bool primed{false};
    bool dry{false};
};

} // namespace

void raise_audio_thread_priority(const Duration period) noexcept {
    static_cast<void>(period);
    DWORD task = 0;
    // The handle is the thread's until it ends; Windows reverts it then.
    static_cast<void>(AvSetMmThreadCharacteristicsW(L"Pro Audio", &task));
}

class WasapiDevice;

// What the device thread needs of the engine's configuration, copied on
// the owner's thread before the thread starts.
struct DeviceSetup final {
    DeviceText output_device{};
    DeviceText input_device{};
    u32 rate{0};
    u32 output_channels{0};
    u32 input_channels{0};
    Duration buffering{};
    bool wants_output{false};
    bool wants_input{false};
    bool output_follows_default{false};
    bool input_follows_default{false};
};

// The system thread's view of the device: it sets flags and the wake
// event, never touches COM objects of ours.
class NotificationClient final : public EndpointNotifications {
public:
    explicit NotificationClient(WasapiDevice& backend) noexcept : backend_(backend) {}

    HRESULT __stdcall QueryInterface(const IID& interface_id, void** object) override;
    ULONG __stdcall AddRef() override;
    ULONG __stdcall Release() override;
    HRESULT __stdcall OnDeviceStateChanged(const wchar_t* id, DWORD state) override;
    HRESULT __stdcall OnDeviceAdded(const wchar_t* id) override;
    HRESULT __stdcall OnDeviceRemoved(const wchar_t* id) override;
    HRESULT __stdcall OnDefaultDeviceChanged(int flow, int role, const wchar_t* id) override;
    HRESULT __stdcall OnPropertyValueChanged(const wchar_t* id, PropertyKey key) override;

private:
    WasapiDevice& backend_;
    AtomicWord references_{1};
};

class WasapiDevice final {
public:
    explicit WasapiDevice(const DeviceSetup& setup) noexcept : setup_(setup), notifications_(*this) {}
    ~WasapiDevice();
    WasapiDevice(const WasapiDevice&) = delete;
    WasapiDevice& operator=(const WasapiDevice&) = delete;
    WasapiDevice(WasapiDevice&&) = delete;
    WasapiDevice& operator=(WasapiDevice&&) = delete;

    // Drops one of the two references (the header); the last one destroys
    // the device.
    void release_reference() noexcept;

    // The notification thread: a flag per event, then the wake.
    void notify(u32 bit) noexcept;
    [[nodiscard]] bool is_ours(const wchar_t* id, Direction& direction) const noexcept;

    static constexpr u32 event_default_render = 1U << 0U;
    static constexpr u32 event_default_capture = 1U << 1U;
    static constexpr u32 event_lost_render = 1U << 2U;
    static constexpr u32 event_lost_capture = 1U << 3U;

    static void run(const StopSignal& stop, void* context) noexcept;

private:
    friend class WasapiBackend;
    [[nodiscard]] bool enter_pass() noexcept;
    void leave_pass() noexcept;
    [[nodiscard]] OperationStatus open_side(Side& side, Direction direction, bool follow_default) noexcept;
    void close_side(Side& side) noexcept;
    [[nodiscard]] bool serve_render(Side& side) noexcept;
    [[nodiscard]] bool serve_capture(Side& side) noexcept;
    bool handle_result(Side& side, HRESULT result) noexcept;
    void handle_events() noexcept;
    void act(const Transition& taken, Side& side) noexcept;
    void take_command() noexcept;

    DeviceSetup setup_;
    AtomicWord references_{2};
    AtomicWord gate_{gate_free};
    AtomicWord finished_{0};
    u32 sequence_{0}; // the owner's
    Engine* engine_{nullptr}; // read inside the gate only
    EndpointEnumerator* enumerator_{nullptr};
    NotificationClient notifications_;
    bool registered_{false};
    Side output_{};
    Side input_{};
    HANDLE wake_{nullptr};
    AtomicWord events_{0};
    // Owner to device thread: the command (sequence << 2 | start or stop)
    // and its answer (the same word).
    AtomicWord command_{0};
    AtomicWord done_{0};
    // The open's outcome (0 pending, 1 opened, 2 failed) and the go (1 run,
    // 2 quit).
    AtomicWord ready_{0};
    AtomicWord go_{0};
    ErrorRecord open_failure_ = ErrorRecord::make(ErrorKind::internal_failure, "stxlib.audio.wasapi.open");
    // Device ids, for matching notifications (written before the
    // notifications are registered, read on their thread).
    wchar_t output_id_[512]{};
    wchar_t input_id_[512]{};
    bool lost_{false};
};


// The owner's side: one reference to the device and the thread.
class WasapiBackend final : public DeviceBackend {
public:
    WasapiBackend() noexcept = default;
    ~WasapiBackend() override;
    WasapiBackend(const WasapiBackend&) = delete;
    WasapiBackend& operator=(const WasapiBackend&) = delete;
    WasapiBackend(WasapiBackend&&) = delete;
    WasapiBackend& operator=(WasapiBackend&&) = delete;

    [[nodiscard]] Backend kind() const noexcept override { return Backend::wasapi; }
    [[nodiscard]] OperationStatus open(Engine& engine) noexcept override;
    [[nodiscard]] OperationStatus start() noexcept override;
    [[nodiscard]] OperationStatus stop() noexcept override;
    void close() noexcept override;

private:
    [[nodiscard]] bool command(u32 kind) noexcept;

    WasapiDevice* device_{nullptr};
    Thread thread_{};
    bool thread_running_{false};
};

HRESULT __stdcall NotificationClient::QueryInterface(const IID& interface_id, void** const object) {
    if (same_guid(interface_id, iid_unknown) || same_guid(interface_id, iid_notification_client)) {
        *object = this;
        static_cast<void>(AddRef());
        return S_OK;
    }
    *object = nullptr;
    return E_NOINTERFACE;
}

// The backend owns this object; the count only keeps COM's rules.
ULONG __stdcall NotificationClient::AddRef() { return references_.fetch_add(1U) + 1U; }
ULONG __stdcall NotificationClient::Release() { return references_.fetch_sub(1U) - 1U; }

HRESULT __stdcall NotificationClient::OnDeviceStateChanged(const wchar_t* const id, const DWORD state) {
    Direction direction = Direction::playback;
    if ((state & state_active) == 0 && backend_.is_ours(id, direction)) {
        backend_.notify(direction == Direction::playback ? WasapiDevice::event_lost_render
                                                         : WasapiDevice::event_lost_capture);
    }
    return S_OK;
}

HRESULT __stdcall NotificationClient::OnDeviceAdded(const wchar_t* const id) {
    static_cast<void>(id);
    return S_OK;
}

HRESULT __stdcall NotificationClient::OnDeviceRemoved(const wchar_t* const id) {
    Direction direction = Direction::playback;
    if (backend_.is_ours(id, direction)) {
        backend_.notify(direction == Direction::playback ? WasapiDevice::event_lost_render
                                                         : WasapiDevice::event_lost_capture);
    }
    return S_OK;
}

HRESULT __stdcall NotificationClient::OnDefaultDeviceChanged(const int flow, const int role, const wchar_t* const id) {
    static_cast<void>(id);
    if (role != role_console) return S_OK;
    if (flow == flow_render) backend_.notify(WasapiDevice::event_default_render);
    if (flow == flow_capture) backend_.notify(WasapiDevice::event_default_capture);
    return S_OK;
}

HRESULT __stdcall NotificationClient::OnPropertyValueChanged(const wchar_t* const id, const PropertyKey key) {
    static_cast<void>(id);
    static_cast<void>(key);
    return S_OK;
}

WasapiDevice::~WasapiDevice() {
    if (wake_ != nullptr) static_cast<void>(CloseHandle(wake_));
}

void WasapiDevice::release_reference() noexcept {
    if (references_.fetch_sub(1U, MemoryOrder::acquire_release) != 1U) return;
    this->~WasapiDevice();
    memory::release(this);
}

// The device thread, before a pass that may call the engine: false once
// the owner closed the gate.
bool WasapiDevice::enter_pass() noexcept {
    u32 expected = gate_free;
    const bool entered = gate_.compare_exchange(expected, gate_in_pass, MemoryOrder::acquire, MemoryOrder::acquire);
    return entered;
}

void WasapiDevice::leave_pass() noexcept {
    gate_.store(gate_free, MemoryOrder::release);
    gate_.notify_all();
}

void WasapiDevice::notify(const u32 bit) noexcept {
    static_cast<void>(events_.fetch_or(bit));
    if (wake_ != nullptr) static_cast<void>(SetEvent(wake_));
}

bool WasapiDevice::is_ours(const wchar_t* const id, Direction& direction) const noexcept {
    if (id == nullptr) return false;
    if (output_id_[0] != 0 && lstrcmpW(id, output_id_) == 0) {
        direction = Direction::playback;
        return true;
    }
    if (input_id_[0] != 0 && lstrcmpW(id, input_id_) == 0) {
        direction = Direction::capture;
        return true;
    }
    return false;
}

OperationStatus WasapiDevice::open_side(Side& side, const Direction direction, const bool follow_default) noexcept {
    const DeviceSetup& setup = setup_;
    side.direction = direction;
    const int flow = direction == Direction::playback ? flow_render : flow_capture;
    HRESULT result = S_OK;
    const DeviceText& named = direction == Direction::playback ? setup.output_device : setup.input_device;
    if (follow_default || named.empty()) {
        result = (*enumerator_).GetDefaultAudioEndpoint(flow, role_console, &side.device);
    } else {
        wchar_t wide[device_text_capacity + 1]{};
        const TextView text = named.view();
        const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.count()),
                                              wide, device_text_capacity);
        if (count <= 0) return host_failure::failed(ErrorKind::not_found, "stxlib.audio.wasapi.open", HostCode::none);
        wide[count] = 0;
        result = (*enumerator_).GetDevice(wide, &side.device);
    }
    if (FAILED(result)) return hresult_failure(result, "stxlib.audio.wasapi.open");
    wchar_t* id = nullptr;
    if (SUCCEEDED((*side.device).GetId(&id)) && id != nullptr) {
        wchar_t* const kept = direction == Direction::playback ? output_id_ : input_id_;
        static_cast<void>(lstrcpynW(kept, id, 512));
        CoTaskMemFree(id);
    }
    void* activated = nullptr;
    result = (*side.device).Activate(iid_audio_client, context_all, nullptr, &activated);
    if (FAILED(result)) return hresult_failure(result, "stxlib.audio.wasapi.open");
    side.client = static_cast<AudioClient*>(activated);
    WAVEFORMATEX* mix = nullptr;
    result = (*side.client).GetMixFormat(&mix);
    if (FAILED(result)) return hresult_failure(result, "stxlib.audio.wasapi.open");
    u32 rate = (*mix).nSamplesPerSec;
    CoTaskMemFree(mix);
    if (rate < minimum_rate || rate > maximum_rate) rate = setup.rate;
    const u32 channels = direction == Direction::playback ? setup.output_channels : setup.input_channels;
    WAVEFORMATEXTENSIBLE format{};
    format.Format.wFormatTag = format_extensible;
    format.Format.nChannels = static_cast<WORD>(channels);
    format.Format.nSamplesPerSec = rate;
    format.Format.wBitsPerSample = 32;
    format.Format.nBlockAlign = static_cast<WORD>(4U * channels);
    format.Format.nAvgBytesPerSec = rate * format.Format.nBlockAlign;
    format.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    format.Samples.wValidBitsPerSample = 32;
    format.dwChannelMask = channels == 1 ? speaker_front_center : (speaker_front_left | speaker_front_right);
    format.SubFormat = subtype_float;
    // REFERENCE_TIME is 100 ns.
    const LONGLONG duration = static_cast<LONGLONG>(setup.buffering.count_nanoseconds() / 100);
    result = (*side.client).Initialize(share_shared, flag_event_callback | flag_autoconvert | flag_src_quality, duration,
                                       0, &format.Format, nullptr);
    if (FAILED(result)) return hresult_failure(result, "stxlib.audio.wasapi.open");
    side.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (side.event == nullptr) {
        return host_failure::failed(ErrorKind::foreign_failure, "stxlib.audio.wasapi.open", HostCode::none,
                                    ForeignCode::of(ForeignFamily::windows_last_error, static_cast<i64>(GetLastError())));
    }
    result = (*side.client).SetEventHandle(side.event);
    if (SUCCEEDED(result)) result = (*side.client).GetBufferSize(&side.buffer_frames);
    if (FAILED(result)) return hresult_failure(result, "stxlib.audio.wasapi.open");
    void* service = nullptr;
    if (direction == Direction::playback) {
        result = (*side.client).GetService(iid_render_client, &service);
        side.render = static_cast<RenderClient*>(service);
    } else {
        result = (*side.client).GetService(iid_capture_client, &service);
        side.capture = static_cast<CaptureClient*>(service);
    }
    if (FAILED(result)) return hresult_failure(result, "stxlib.audio.wasapi.open");
    LONGLONG shared_period = 0;
    LONGLONG minimum_period = 0;
    static_cast<void>((*side.client).GetDevicePeriod(&shared_period, &minimum_period));
    LONGLONG stream_latency = 0;
    static_cast<void>((*side.client).GetStreamLatency(&stream_latency));
    side.format.rate = rate;
    side.format.channels = channels;
    side.format.format = SampleFormat::f32;
    // The period: the engine's shared period (REFERENCE_TIME, 100 ns),
    // about 10 ms, on which the event fires; the buffer (the buffering) is
    // the inventory's ceiling, of which we queue only the level.
    u64 period = static_cast<u64>(shared_period > 0 ? shared_period : 100000) * rate / 10000000U;
    if (period == 0) period = 1;
    if (period > side.buffer_frames) period = side.buffer_frames;
    if (period > maximum_device_frames) period = maximum_device_frames;
    side.format.period_frames = static_cast<u32>(period);
    side.format.queue_frames = direction == Direction::playback ? side.buffer_frames : 0U;
    // The stream's own latency (the engine's mix and the device); the
    // queue is the inventory, which the engine adds.
    side.format.latency = Duration::nanoseconds(static_cast<i64>(stream_latency) * 100);
    side.frame_bytes = 4U * channels;
    side.primed = false;
    side.dry = false;
    return OperationStatus::success();
}

void WasapiDevice::close_side(Side& side) noexcept {
    if (side.client != nullptr && side.running) static_cast<void>((*side.client).Stop());
    side.running = false;
    release(side.render);
    release(side.capture);
    release(side.client);
    release(side.device);
    if (side.event != nullptr) static_cast<void>(CloseHandle(side.event));
    side.event = nullptr;
}

void WasapiDevice::act(const Transition& taken, Side& side) noexcept {
    Engine& engine = *engine_;
    switch (taken.action) {
    case MachineAction::reroute: {
        const bool was_running = side.running;
        const DeviceFormat previous = side.format;
        close_side(side);
        const OperationStatus opened = open_side(side, side.direction, true);
        // The engine's scratch and resampler were made for the old rate and
        // channels; a new default that differs is not taken mid-stream.
        if (opened.failed() || side.format.rate != previous.rate || side.format.channels != previous.channels) {
            close_side(side);
            act(engine.apply(MachineInput::reroute_failed, side.direction), side);
            return;
        }
        if (was_running && SUCCEEDED((*side.client).Start())) side.running = true;
        engine.rerouted(side.direction);
        return;
    }
    case MachineAction::report_lost:
    case MachineAction::report_failure:
        lost_ = true;
        return;
    case MachineAction::none:
    case MachineAction::ignored:
    case MachineAction::refuse:
    case MachineAction::start_device:
    case MachineAction::drain_device:
    case MachineAction::stop_device:
    case MachineAction::report_changed:
        return;
    }
}

bool WasapiDevice::handle_result(Side& side, const HRESULT result) noexcept {
    Engine& engine = *engine_;
    const Classification classification = classify_wasapi_result(static_cast<u32>(result));
    if (classification.kind != Classified::input) return true;
    if (classification.input == MachineInput::backend_failure) {
        const OperationStatus status = hresult_failure(result, "stxlib.audio.wasapi.transfer");
        engine.record_failure(*status.error());
    }
    act(engine.apply(classification.input, side.direction), side);
    return !lost_ && side.client != nullptr;
}

void WasapiDevice::handle_events() noexcept {
    Engine& engine = *engine_;
    const u32 events = events_.exchange(0);
    if (events == 0) return;
    if ((events & event_lost_render) != 0 && output_.client != nullptr) {
        const Classification lost = classify_wasapi_signal(WasapiSignal::device_removed);
        act(engine.apply(lost.input, Direction::playback), output_);
    }
    if ((events & event_lost_capture) != 0 && input_.client != nullptr) {
        const Classification lost = classify_wasapi_signal(WasapiSignal::device_removed);
        act(engine.apply(lost.input, Direction::capture), input_);
    }
    if ((events & event_default_render) != 0 && output_.client != nullptr) {
        const Classification changed = classify_wasapi_signal(WasapiSignal::default_changed);
        act(engine.apply(changed.input, Direction::playback), output_);
    }
    if ((events & event_default_capture) != 0 && input_.client != nullptr) {
        const Classification changed = classify_wasapi_signal(WasapiSignal::default_changed);
        act(engine.apply(changed.input, Direction::capture), input_);
    }
}

bool WasapiDevice::serve_render(Side& side) noexcept {
    Engine& engine = *engine_;
    UINT32 padding = 0;
    HRESULT result = (*side.client).GetCurrentPadding(&padding);
    if (FAILED(result)) return handle_result(side, result);
    // Shared mode reports no underrun: an empty queue after the first fill
    // is one (counted once until the queue holds a period again).
    if (side.primed && padding == 0) {
        if (!side.dry) engine.note_output_underflow();
        side.dry = true;
    } else if (padding >= side.format.period_frames) {
        side.dry = false;
    }
    // Top the queue up to the inventory's level, within the buffer.
    UINT32 free_frames = side.buffer_frames - padding;
    const u32 wanted = engine.output_wanted(padding);
    if (free_frames > wanted) free_frames = wanted;
    if (free_frames > maximum_device_frames) free_frames = maximum_device_frames;
    if (free_frames == 0) return true;
    side.primed = true;
    BYTE* data = nullptr;
    result = (*side.render).GetBuffer(free_frames, &data);
    if (FAILED(result)) return handle_result(side, result);
    DeviceTiming timing{};
    timing.now = IntervalTime::now();
    timing.delay = Duration::nanoseconds(static_cast<i64>(padding) * 1000000000LL / side.format.rate);
    engine.render(data, free_frames, timing);
    result = (*side.render).ReleaseBuffer(free_frames, 0);
    if (FAILED(result)) return handle_result(side, result);
    return true;
}

bool WasapiDevice::serve_capture(Side& side) noexcept {
    Engine& engine = *engine_;
    for (;;) {
        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        const HRESULT result = (*side.capture).GetBuffer(&data, &frames, &flags, nullptr, nullptr);
        if (result == buffer_empty) return true;
        if (FAILED(result)) return handle_result(side, result);
        DeviceTiming timing{};
        timing.now = IntervalTime::now();
        if ((flags & buffer_silent) != 0) {
            // The engine reads silence from a zeroed buffer of its own size.
            if (side.silence.count() < static_cast<usize>(frames) * side.frame_bytes) {
                OperationResult<Buffer<Byte>> made =
                    Buffer<Byte>::allocate_zeroed(static_cast<usize>(frames) * side.frame_bytes);
                if (made.succeeded()) side.silence = static_cast<OperationResult<Buffer<Byte>>&&>(made).take_value();
            }
            if (side.silence.count() >= static_cast<usize>(frames) * side.frame_bytes) {
                engine.capture(side.silence.view().data(), frames, timing);
            }
        } else {
            engine.capture(data, frames, timing);
        }
        const HRESULT released = (*side.capture).ReleaseBuffer(frames);
        if (FAILED(released)) return handle_result(side, released);
    }
}

void WasapiDevice::take_command() noexcept {
    const u32 command = command_.exchange(0);
    if (command == 0) return;
    const u32 kind = command & command_mask;
    Side* const sides[2] = {&input_, &output_};
    for (Side* const held : sides) {
        Side& side = *held;
        if (side.client == nullptr) continue;
        if (kind == command_start && !side.running) {
            // Prefill the render buffer with what the engine has, so the
            // first period is not a gap.
            if (side.direction == Direction::playback) static_cast<void>(serve_render(side));
            if (SUCCEEDED((*side.client).Start())) side.running = true;
        } else if (kind == command_stop && side.running) {
            static_cast<void>((*side.client).Stop());
            static_cast<void>((*side.client).Reset());
            side.running = false;
            // Reset emptied the queue: the next fill primes it again.
            side.primed = false;
            side.dry = false;
        }
    }
    done_.store(command, MemoryOrder::release);
    done_.notify_all();
}

void WasapiDevice::run(const StopSignal& stop, void* const context) noexcept {
    WasapiDevice& backend = *static_cast<WasapiDevice*>(context);
    const DeviceSetup& setup = backend.setup_;
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool must_uninitialize = SUCCEEDED(initialized);
    OperationStatus opened = OperationStatus::success();
    if (FAILED(initialized) && initialized != changed_mode) {
        opened = hresult_failure(initialized, "stxlib.audio.wasapi.open");
    }
    if (opened.succeeded()) {
        void* made = nullptr;
        const HRESULT created =
            CoCreateInstance(clsid_device_enumerator, nullptr, context_all, iid_device_enumerator, &made);
        if (FAILED(created)) {
            opened = hresult_failure(created, "stxlib.audio.wasapi.open");
        } else {
            backend.enumerator_ = static_cast<EndpointEnumerator*>(made);
        }
    }
    if (opened.succeeded() && setup.wants_output) {
        opened = backend.open_side(backend.output_, Direction::playback, setup.output_follows_default);
    }
    if (opened.succeeded() && setup.wants_input) {
        opened = backend.open_side(backend.input_, Direction::capture, setup.input_follows_default);
    }
    if (opened.failed()) {
        backend.open_failure_ = *opened.error();
        backend.ready_.store(2U, MemoryOrder::release);
        backend.ready_.notify_all();
    } else {
        backend.ready_.store(1U, MemoryOrder::release);
        backend.ready_.notify_all();
        for (;;) {
            const u32 go = backend.go_.load(MemoryOrder::acquire);
            if (go != 0) break;
            static_cast<void>(backend.go_.wait(go, MemoryOrder::acquire));
        }
    }
    if (opened.succeeded() && backend.go_.load(MemoryOrder::acquire) == 1U) {
        if (SUCCEEDED((*backend.enumerator_).RegisterEndpointNotificationCallback(&backend.notifications_))) {
            backend.registered_ = true;
        }
        const Duration period = Duration::nanoseconds(
            static_cast<i64>(backend.output_.client != nullptr ? backend.output_.format.period_frames
                                                               : backend.input_.format.period_frames) *
            1000000000LL / setup.rate);
        raise_audio_thread_priority(period);
        while (!stop.requested()) {
            HANDLE handles[3]{};
            DWORD count = 0;
            handles[count] = backend.wake_;
            ++count;
            if (backend.output_.event != nullptr) {
                handles[count] = backend.output_.event;
                ++count;
            }
            if (backend.input_.event != nullptr) {
                handles[count] = backend.input_.event;
                ++count;
            }
            static_cast<void>(WaitForMultipleObjects(count, handles, FALSE, 2000));
            if (stop.requested()) break;
            // A pass: everything that may call the engine (the header).
            if (!backend.enter_pass()) break;
            Engine& engine = *backend.engine_;
            backend.take_command();
            backend.handle_events();
            if (!backend.lost_) {
                const bool served = !backend.input_.running || backend.serve_capture(backend.input_);
                if (served && backend.output_.running) static_cast<void>(backend.serve_render(backend.output_));
            }
            engine.deliver_notices();
            backend.leave_pass();
        }
        if (backend.registered_) {
            static_cast<void>((*backend.enumerator_).UnregisterEndpointNotificationCallback(&backend.notifications_));
            backend.registered_ = false;
        }
    }
    // Answer a command left waiting.
    const u32 left = backend.command_.exchange(0);
    if (left != 0) {
        backend.done_.store(left, MemoryOrder::release);
        backend.done_.notify_all();
    }
    // The COM objects end on the thread that made them.
    backend.close_side(backend.output_);
    backend.close_side(backend.input_);
    release(backend.enumerator_);
    if (must_uninitialize) CoUninitialize();
    backend.finished_.store(1U, MemoryOrder::release);
    backend.finished_.notify_all();
    backend.release_reference();
}

WasapiBackend::~WasapiBackend() { close(); }

OperationStatus WasapiBackend::open(Engine& engine) noexcept {
    engine.set_backend(Backend::wasapi);
    DeviceSetup setup{};
    setup.output_device = engine.output_device();
    setup.input_device = engine.input_device();
    setup.rate = engine.rate();
    setup.output_channels = engine.output_channels();
    setup.input_channels = engine.input_channels();
    setup.buffering = engine.buffering();
    setup.wants_output = engine.wants_output();
    setup.wants_input = engine.wants_input();
    setup.output_follows_default = engine.follows_default(Direction::playback);
    setup.input_follows_default = engine.follows_default(Direction::capture);
    void* const block = memory::allocate(sizeof(WasapiDevice), alignof(WasapiDevice));
    if (block == nullptr) {
        return host_failure::failed(ErrorKind::out_of_memory, "stxlib.audio.wasapi.open", HostCode::none);
    }
    device_ = ::new (block) WasapiDevice(setup);
    WasapiDevice& device = *device_;
    device.engine_ = &engine;
    device.wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (device.wake_ == nullptr) {
        const OperationStatus failure =
            host_failure::failed(ErrorKind::foreign_failure, "stxlib.audio.wasapi.open", HostCode::none,
                                 ForeignCode::of(ForeignFamily::windows_last_error, static_cast<i64>(GetLastError())));
        // No thread yet: its reference is the owner's to drop too.
        device.release_reference();
        close();
        return failure;
    }
    OperationResult<Thread> started = Thread::start(&WasapiDevice::run, device_, device_thread_stack);
    if (started.failed()) {
        const OperationStatus failure = started.status();
        // No thread: its reference is the owner's to drop too.
        device.release_reference();
        close();
        return failure;
    }
    thread_ = static_cast<OperationResult<Thread>&&>(started).take_value();
    thread_running_ = true;
    const IntervalTime deadline = IntervalTime::now().after(open_limit);
    for (;;) {
        const u32 seen = device.ready_.load(MemoryOrder::acquire);
        if (seen != 0) break;
        if (device.ready_.wait_until(seen, deadline) == WaitResult::timed_out) break;
    }
    const u32 ready = device.ready_.load(MemoryOrder::acquire);
    if (ready != 1U) {
        // A timed-out open leaves the thread in its COM calls; close() does
        // not wait for them beyond its limit (the header).
        const OperationStatus failure =
            ready == 2U ? OperationStatus::failure(device.open_failure_)
                        : host_failure::failed(ErrorKind::limit_exceeded, "stxlib.audio.wasapi.open", HostCode::timed_out);
        close();
        return failure;
    }
    if (setup.wants_output) {
        const OperationResult<AdmittedFormat> admitted = engine.admit(device.output_.format);
        const OperationStatus prepared =
            admitted.failed() ? admitted.status() : engine.prepare_output(*admitted.value());
        if (prepared.failed()) {
            close();
            return prepared;
        }
    }
    if (setup.wants_input) {
        const OperationResult<AdmittedFormat> admitted = engine.admit(device.input_.format);
        const OperationStatus prepared =
            admitted.failed() ? admitted.status() : engine.prepare_input(*admitted.value());
        if (prepared.failed()) {
            close();
            return prepared;
        }
    }
    device.go_.store(1U, MemoryOrder::release);
    device.go_.notify_all();
    return OperationStatus::success();
}

// Posts `kind` with the next sequence number and waits for its answer
// within command_limit. False on the timeout, with the command withdrawn
// when the thread had not taken it yet.
bool WasapiBackend::command(const u32 kind) noexcept {
    WasapiDevice& device = *device_;
    device.sequence_ = (device.sequence_ + 1U) & (~0U >> 2U);
    const u32 word = device.sequence_ << 2U | kind;
    device.command_.store(word, MemoryOrder::release);
    static_cast<void>(SetEvent(device.wake_));
    const IntervalTime deadline = IntervalTime::now().after(command_limit);
    for (;;) {
        const u32 seen = device.done_.load(MemoryOrder::acquire);
        if (seen == word) return true;
        if (device.done_.wait_until(seen, deadline) == WaitResult::timed_out) {
            if (device.done_.load(MemoryOrder::acquire) == word) return true;
            u32 expected = word;
            static_cast<void>(
                device.command_.compare_exchange(expected, 0, MemoryOrder::acquire_release, MemoryOrder::acquire));
            return false;
        }
    }
}

OperationStatus WasapiBackend::start() noexcept {
    if (!thread_running_) return host_failure::failed(ErrorKind::disposed, "stxlib.audio.wasapi", HostCode::none);
    if (command(command_start)) return OperationStatus::success();
    return host_failure::failed(ErrorKind::limit_exceeded, "stxlib.audio.wasapi.start", HostCode::timed_out);
}

OperationStatus WasapiBackend::stop() noexcept {
    if (!thread_running_) return OperationStatus::success();
    if (command(command_stop)) return OperationStatus::success();
    // The thread has not answered: it may still be calling the program.
    return host_failure::failed(ErrorKind::limit_exceeded, "stxlib.audio.wasapi.stop", HostCode::timed_out);
}

void WasapiBackend::close() noexcept {
    if (device_ == nullptr) return;
    WasapiDevice& device = *device_;
    if (thread_running_) {
        thread_.request_stop();
        device.go_.store(2U, MemoryOrder::release);
        device.go_.notify_all();
        if (device.wake_ != nullptr) static_cast<void>(SetEvent(device.wake_));
        // Shut the gate: after this the thread never calls the engine.
        IntervalTime deadline = IntervalTime::now().after(close_limit);
        for (;;) {
            u32 expected = gate_free;
            const bool closed = device.gate_.compare_exchange(expected, gate_closed, MemoryOrder::acquire_release,
                                                              MemoryOrder::acquire);
            if (closed) break;
            if (device.gate_.wait_until(expected, deadline) != WaitResult::timed_out) continue;
            // A pass still running after the limit is inside the program's
            // callback or a device call made from it: the engine cannot go
            // under it (the header's one unbounded wait).
            // stxc-wait: peer the device thread's pass in progress, inside the program's callback; go_, the stop and the wake above end its own waits
            static_cast<void>(device.gate_.wait(gate_in_pass, MemoryOrder::acquire));
        }
        deadline = IntervalTime::now().after(close_limit);
        for (;;) {
            const u32 seen = device.finished_.load(MemoryOrder::acquire);
            if (seen != 0) break;
            if (device.finished_.wait_until(seen, deadline) == WaitResult::timed_out) break;
        }
        if (device.finished_.load(MemoryOrder::acquire) != 0) {
            // stxc-wait: join request_stop() and go_ above; the thread stored finished_ as its entry's last step
            static_cast<void>(thread_.join());
        } else {
            // Still in a COM call: it keeps its own reference and ends alone.
            static_cast<void>(thread_.abandon());
        }
        thread_running_ = false;
    }
    device_ = nullptr;
    device.release_reference();
}

OperationResult<Unique<DeviceBackend>> make_wasapi_backend() noexcept {
    OperationResult<Unique<WasapiBackend>> made = Unique<WasapiBackend>::make();
    if (made.failed()) {
        const OperationStatus status = made.status();
        return OperationResult<Unique<DeviceBackend>>::failure(*status.error());
    }
    Unique<DeviceBackend> result = static_cast<OperationResult<Unique<WasapiBackend>>&&>(made).take_value();
    return OperationResult<Unique<DeviceBackend>>::success(static_cast<Unique<DeviceBackend>&&>(result));
}

// On the calling thread: an apartment of its own if it has none.
OperationStatus list_wasapi_devices(DeviceList& devices) noexcept {
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool must_uninitialize = SUCCEEDED(initialized);
    if (FAILED(initialized) && initialized != changed_mode) return hresult_failure(initialized, "stxlib.audio.wasapi.list");
    void* made = nullptr;
    HRESULT result = CoCreateInstance(clsid_device_enumerator, nullptr, context_all, iid_device_enumerator, &made);
    if (FAILED(result)) {
        if (must_uninitialize) CoUninitialize();
        return hresult_failure(result, "stxlib.audio.wasapi.list");
    }
    EndpointEnumerator* enumerator = static_cast<EndpointEnumerator*>(made);
    for (int side = 0; side < 2; ++side) {
        const int flow = side == 0 ? flow_render : flow_capture;
        // The default's id, to mark it.
        wchar_t default_id[512]{};
        Endpoint* fallback = nullptr;
        if (SUCCEEDED((*enumerator).GetDefaultAudioEndpoint(flow, role_console, &fallback))) {
            wchar_t* id = nullptr;
            if (SUCCEEDED((*fallback).GetId(&id)) && id != nullptr) {
                static_cast<void>(lstrcpynW(default_id, id, 512));
                CoTaskMemFree(id);
            }
            release(fallback);
        }
        EndpointCollection* collection = nullptr;
        if (FAILED((*enumerator).EnumAudioEndpoints(flow, state_active, &collection))) continue;
        UINT count = 0;
        static_cast<void>((*collection).GetCount(&count));
        for (UINT index = 0; index < count; ++index) {
            Endpoint* device = nullptr;
            if (FAILED((*collection).Item(index, &device))) continue;
            DeviceInfo entry{};
            wchar_t* id = nullptr;
            if (SUCCEEDED((*device).GetId(&id)) && id != nullptr) {
                entry.id = text_of_wide(id);
                entry.is_default = lstrcmpW(id, default_id) == 0;
                CoTaskMemFree(id);
            }
            DevicePropertyStore* store = nullptr;
            if (SUCCEEDED((*device).OpenPropertyStore(storage_read, &store))) {
                Variant value{};
                if (SUCCEEDED((*store).GetValue(key_friendly_name, &value))) {
                    if (value.type == variant_wide_text) entry.name = text_of_wide(static_cast<const wchar_t*>(value.value));
                    // PropVariantClear for VT_LPWSTR frees the string.
                    if (value.type == variant_wide_text && value.value != nullptr) CoTaskMemFree(value.value);
                }
                release(store);
            }
            entry.backend = Backend::wasapi;
            entry.direction = side == 0 ? Direction::playback : Direction::capture;
            entry.channels = maximum_channels;
            if (!entry.id.empty()) devices.append(entry);
            release(device);
        }
        release(collection);
    }
    release(enumerator);
    if (must_uninitialize) CoUninitialize();
    return OperationStatus::success();
}

} // namespace stxlib::audio::detail
