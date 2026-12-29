// The display surface on FreeBSD and Linux (surface.hpp): the framebuffer
// device (/dev/fb0), the virtual terminal on the screen and the evdev input
// devices (/dev/input/event0..15). This file is what the two systems share;
// the calls that differ are in surface_framebuffer_os.hpp's two files
// (owner 2026-12-15: nothing that only one system has). On the appliance
// the boot device ruleset shows these nodes to the foreground target's
// group only (appliance/C2_DESIGN.md, "Devices").
//
// - The framebuffer: geometry and pages from surface_os, mapped shared and
//   sealed (surface_os::map_framebuffer). The mapping is the screen: only
//   copy_bands' stores touch it, and it is never a system call's buffer
//   (on FreeBSD arm64 a write(2) from it to a file or a pipe panics the
//   kernel; map_framebuffer says why).
//   The caller draws into shadow pixels (BGRA8, from STXlib's allocator)
//   and present copies the damaged rows (surface_blit::plan_rows), into
//   the hidden page then panning to it where there are two pages, else
//   into the one page.
// - The terminal: open takes the keyboard off it and puts switching under
//   the process; the first present puts it in graphics mode, copying the
//   whole surface, so the screen goes from the terminal's text to the first
//   frame. A switch away (SIGUSR1) stops present (inactive) and is let go
//   once no present is copying; the switch back (SIGUSR2) is answered, and
//   the next present writes every page whole again. While another terminal
//   holds the screen, input is read and dropped (evdev gives every reader
//   every event, whichever terminal is shown); the tracker still follows it,
//   so held modifiers stay right.
// - Ending: the first SIGTERM, SIGINT or SIGHUP is a close event; a second
//   puts the terminal back and goes on to the handler before (the default:
//   the process ends). A crash signal puts the terminal back, then goes on
//   to the handler before. atexit puts it back for a process that exits
//   with the surface open.
// - Input: every event device that opens, probed for its axes; looked for
//   again every two seconds of waiting, so a device plugged in later is
//   taken. A device whose read fails other than with EAGAIN or EINTR
//   (unplugged) is closed and its contacts cancelled.
//
// One surface per process (core/surface.cpp claims it), so the state is
// one static object; nothing is allocated but the shadow pixels.
//
// Early exits (decision 2026-11-15): every foreign call here is a kernel
// interface. open() records each resource in the state only after the call
// that acquired it succeeded, and on any failure releases what it holds in
// reverse order (undo_open), so an early exit at any call leaves either
// nothing acquired or the state naming exactly what is held. The signal
// path reads only what the state published before it armed the restore
// (release stores, read with acquire loads), and calls only ioctl, write,
// sigaction and raise.

#include "core/host_failure.hpp"
#include "core/surface_blit.hpp"
#include "core/surface_input.hpp"
#include "core/surface_keys.hpp"
#include "hosted/surface_backend.hpp"
#include "hosted/surface_framebuffer_os.hpp"
#include "stxlib/clocks.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/tracing_marks.hpp"

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

namespace stxlib::detail {

// The bands one present plans at most (more damage joins the bands below
// it: surface_blit::plan_rows).
inline constexpr usize surface_bands_max = 64U;

struct SurfaceState final {
    SurfaceOptions options{};
    int framebuffer{-1};
    surface_os::FramebufferGeometry geometry{};
    // The mapped screen: present's copy_bands is its only reader and
    // writer; no system call is ever given it.
    Byte* screen{nullptr};
    usize screen_bytes{0U};
    surface_blit::FramebufferFormat format{surface_blit::FramebufferFormat::bgrx8888};
    SurfacePixelOrder order{SurfacePixelOrder::bgrx};
    int terminal{-1};
    u32 terminal_number{0U};
    bool terminal_taken{false};
    // The wake pipe the signal handlers write: 'R' a switch away, 'A' the
    // switch back, 'T' a request to end.
    int wake_read{-1};
    int wake_write{-1};
    bool signals_installed{false};
    int inputs[surface_input::devices_max]{};
    surface_input::EventLayout layout{24U, 16U};
    Byte* shadow{nullptr};
    usize shadow_bytes{0U};
    u32 width{0U};
    u32 height{0U};
    // present's own (the present thread): the first present took the
    // screen (graphics mode); the page shown; whether this present writes
    // the page whole; the last frame's bands (what the hidden page lacks
    // besides this frame's damage).
    bool graphics{false};
    u32 shown_page{0U};
    bool whole_pending{true};
    surface_blit::RowBand previous[surface_bands_max]{};
    usize previous_count{0U};
    // The switch back asks present (from the input thread) to write every
    // page whole.
    std::atomic<bool> repaint_requested{false};
    // The surface holds the screen; a present is copying. present reads
    // active after setting presenting, a release clears active then waits
    // for presenting to clear (both sequentially consistent), so a release
    // is answered only when no copy can still reach the screen.
    std::atomic<bool> active{false};
    std::atomic<bool> presenting{false};
    // What the signal path puts back (written before restore_armed) and
    // the handlers before open (put back by close and by the signal path).
    surface_os::TerminalSaved terminal_saved{};
    surface_os::FramebufferSaved framebuffer_saved{};
    struct sigaction previous_switch[2]{};
    struct sigaction previous_end[3]{};
    struct sigaction previous_crash[6]{};
    // read_events' own (the input thread).
    surface_input::Tracker tracker{1U, 1U};
    // When devices were last looked for (interval clock, milliseconds).
    u64 last_scan_ms{0U};
    // Events a read produced beyond the caller's capacity, given out first
    // on the next read (surface_backend::backlog_max: room for 256 read
    // events and the loss reserve).
    SurfaceEvent backlog[256U + surface_input::devices_max * surface_input::slots_max]{};
    usize backlog_count{0U};
    usize backlog_next{0U};
};

} // namespace stxlib::detail

namespace stxlib::surface_backend {

namespace {

using detail::SurfaceState;

constexpr u32 side_max = 16384U;
constexpr usize reads_per_device_max = 16U;
constexpr usize events_per_read = 64U;
// The backlog keeps this much for events no record carries: each device's
// contacts cancelled when it is unplugged, at most once per device in one
// read_events. The device and wake readers never take it.
constexpr usize loss_reserve = static_cast<usize>(surface_input::devices_max) * surface_input::slots_max;
// The largest record a system's struct input_event may have here.
constexpr usize record_bytes_max = 64U;
constexpr u64 scan_interval_ms = 2000U;
// How long a switch away waits for a present still copying: 1 ms turns, at
// most a second (a present copies one screen in a few milliseconds).
constexpr u32 release_wait_turns = 1000U;
constexpr int release_signal = SIGUSR1;
constexpr int acquire_signal = SIGUSR2;
constexpr usize end_signal_count = 3U;
constexpr int end_signals[end_signal_count] = {SIGTERM, SIGINT, SIGHUP};
constexpr usize crash_signal_count = 6U;
static_assert(sizeof(SurfaceState{}.previous_end) / sizeof(struct sigaction) == end_signal_count &&
                  sizeof(SurfaceState{}.previous_crash) / sizeof(struct sigaction) == crash_signal_count,
              "a saved handler per signal");
constexpr int crash_signals[crash_signal_count] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP};

SurfaceState surface_state;

// This module's own copy of the open surface's state and of what its
// signal path reads. The claim is the process's (ProcessState::
// surface_claimed, core/surface.cpp), so only the module holding the claim
// ever fills these, and a second module's open is refused busy before its
// backend runs (audit 2026-12-20 L01-014).
//
// What the signal path reads: each saved mode (in surface_state) is written
// before its descriptor is published (release), and restore_armed is set
// after the first. The descriptors stay open until restore_screen has run.
std::atomic<bool> restore_armed{false};
std::atomic<int> signal_terminal{-1};
std::atomic<int> signal_framebuffer{-1};
std::atomic<int> signal_wake{-1};
std::atomic<u32> end_requests{0U};
std::atomic<bool> exit_hook_registered{false};

[[nodiscard]] ErrorRecord errno_record(const Operation operation, const int code) noexcept {
    ErrorKind kind = ErrorKind::io_failure;
    if (code == ENOENT || code == ENXIO || code == ENODEV) kind = ErrorKind::not_found;
    if (code == EACCES || code == EPERM) kind = ErrorKind::permission_denied;
    if (code == ENOMEM) kind = ErrorKind::out_of_memory;
    const ErrorRecord record =
        host_failure::record(kind, operation, HostCode::none, ForeignCode::of(ForeignFamily::posix_errno, code));
    return record;
}

[[nodiscard]] u64 now_ms() noexcept { return static_cast<u64>(IntervalTime::now().count_nanoseconds() / 1000000); }

// The terminal and the framebuffer as they were, once: from close, the
// signal path or atexit, whichever comes first. Async-signal-safe.
STXLIB_UNTRACED void restore_screen() noexcept {
    if (!restore_armed.exchange(false, std::memory_order_acq_rel)) return;
    const int terminal = signal_terminal.load(std::memory_order_acquire);
    if (terminal >= 0) surface_os::restore_terminal(terminal, surface_state.terminal_saved);
    const int framebuffer = signal_framebuffer.load(std::memory_order_acquire);
    if (framebuffer >= 0) surface_os::restore_framebuffer(framebuffer, surface_state.framebuffer_saved);
}

STXLIB_UNTRACED void restore_at_exit() noexcept { restore_screen(); }

STXLIB_UNTRACED void wake_with(const char letter) noexcept {
    const int wake = signal_wake.load(std::memory_order_acquire);
    if (wake < 0) return;
    const int saved_errno = errno;
    // stxc-wait: peer the wake pipe is non-blocking (O_NONBLOCK): a full pipe drops the letter, never blocks
    (void)::write(wake, &letter, 1U);
    errno = saved_errno;
}

// SIGUSR1 and SIGUSR2: the terminal asks to switch away, or switched back.
STXLIB_UNTRACED void switch_signal(const int number) noexcept { wake_with(number == release_signal ? 'R' : 'A'); }

STXLIB_UNTRACED [[nodiscard]] usize end_index(const int number) noexcept {
    usize found = 0U;
    for (usize index = 0U; index < end_signal_count; ++index) {
        if (end_signals[index] == number) found = index;
    }
    return found;
}

// SIGTERM, SIGINT, SIGHUP: the first is a close event; a second means the
// program did not end, so the screen is put back and the handler before
// gets the signal (the default ends the process), delivered when this
// handler returns.
STXLIB_UNTRACED void end_signal(const int number) noexcept {
    if (end_requests.fetch_add(1U, std::memory_order_acq_rel) == 0U) {
        wake_with('T');
        return;
    }
    restore_screen();
    (void)sigaction(number, &surface_state.previous_end[end_index(number)], nullptr);
    (void)raise(number);
}

// A crash: the screen put back, then the handler before. A fault the
// kernel raised happens again when this handler returns, now going to the
// handler before; abort() and a signal another process sent do not, so
// they are raised again.
STXLIB_UNTRACED void crash_signal(const int number, siginfo_t* const info, void* const context) noexcept {
    (void)context;
    restore_screen();
    usize found = 0U;
    for (usize index = 0U; index < crash_signal_count; ++index) {
        if (crash_signals[index] == number) found = index;
    }
    (void)sigaction(number, &surface_state.previous_crash[found], nullptr);
    const bool sent =
        number == SIGABRT || info == nullptr || (*info).si_code == SI_USER || (*info).si_code == SI_QUEUE;
    if (sent) (void)raise(number);
}

void install_signals(SurfaceState& state) noexcept {
    struct sigaction switching{};
    switching.sa_handler = &switch_signal;
    (void)sigemptyset(&switching.sa_mask);
    switching.sa_flags = SA_RESTART;
    (void)sigaction(release_signal, &switching, &surface_state.previous_switch[0]);
    (void)sigaction(acquire_signal, &switching, &surface_state.previous_switch[1]);
    struct sigaction ending{};
    ending.sa_handler = &end_signal;
    (void)sigemptyset(&ending.sa_mask);
    ending.sa_flags = SA_RESTART;
    for (usize index = 0U; index < end_signal_count; ++index) {
        (void)sigaction(end_signals[index], &ending, &surface_state.previous_end[index]);
    }
    struct sigaction crashing{};
    crashing.sa_sigaction = &crash_signal;
    (void)sigemptyset(&crashing.sa_mask);
    crashing.sa_flags = SA_SIGINFO;
    for (usize index = 0U; index < crash_signal_count; ++index) {
        (void)sigaction(crash_signals[index], &crashing, &surface_state.previous_crash[index]);
    }
    state.signals_installed = true;
}

void remove_signals(SurfaceState& state) noexcept {
    if (!state.signals_installed) return;
    (void)sigaction(release_signal, &surface_state.previous_switch[0], nullptr);
    (void)sigaction(acquire_signal, &surface_state.previous_switch[1], nullptr);
    for (usize index = 0U; index < end_signal_count; ++index) {
        (void)sigaction(end_signals[index], &surface_state.previous_end[index], nullptr);
    }
    for (usize index = 0U; index < crash_signal_count; ++index) {
        (void)sigaction(crash_signals[index], &surface_state.previous_crash[index], nullptr);
    }
    state.signals_installed = false;
}

void close_input(SurfaceState& state, const u32 index) noexcept {
    if (state.inputs[index] >= 0) (void)::close(state.inputs[index]);
    state.inputs[index] = -1;
}

// Releases everything the state holds, in reverse order of acquisition,
// the screen put back first (while its descriptors are still open).
void undo_open(SurfaceState& state) noexcept {
    state.active.store(false, std::memory_order_seq_cst);
    restore_screen();
    remove_signals(state);
    signal_wake.store(-1, std::memory_order_release);
    signal_terminal.store(-1, std::memory_order_release);
    signal_framebuffer.store(-1, std::memory_order_release);
    for (u32 index = 0U; index < surface_input::devices_max; ++index) close_input(state, index);
    if (state.terminal >= 0) (void)::close(state.terminal);
    state.terminal = -1;
    state.terminal_taken = false;
    if (state.wake_read >= 0) (void)::close(state.wake_read);
    if (state.wake_write >= 0) (void)::close(state.wake_write);
    state.wake_read = -1;
    state.wake_write = -1;
    if (state.shadow != nullptr) memory::release(state.shadow);
    state.shadow = nullptr;
    state.shadow_bytes = 0U;
    if (state.screen != nullptr) (void)munmap(state.screen, state.screen_bytes);
    state.screen = nullptr;
    state.screen_bytes = 0U;
    if (state.framebuffer >= 0) (void)::close(state.framebuffer);
    state.framebuffer = -1;
    state.graphics = false;
    state.backlog_count = 0U;
    state.backlog_next = 0U;
}

// "/dev/input/event<index>" into path (index below 100).
void event_path(const u32 index, char (&path)[24]) noexcept {
    const char prefix[] = "/dev/input/event";
    usize at = 0U;
    for (; prefix[at] != '\0'; ++at) path[at] = prefix[at];
    if (index >= 10U) {
        path[at] = static_cast<char>('0' + static_cast<char>(index / 10U));
        at += 1U;
    }
    path[at] = static_cast<char>('0' + static_cast<char>(index % 10U));
    path[at + 1U] = '\0';
}

struct ScanCount final {
    u32 opened;
    u32 refused;
};

// Opens every event device not held yet, with its axes given to the
// tracker. Counts the devices that opened and those refused for
// permission.
[[nodiscard]] ScanCount scan_inputs(SurfaceState& state, const u64 time_ms) noexcept {
    ScanCount count{0U, 0U};
    for (u32 index = 0U; index < surface_input::devices_max; ++index) {
        if (state.inputs[index] >= 0) continue;
        char path[24] = {};
        event_path(index, path);
        const int device = ::open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (device < 0) {
            if (errno == EACCES || errno == EPERM) count.refused += 1U;
            continue;
        }
        state.inputs[index] = device;
        state.tracker.set_axes(index, surface_os::probe_device(device));
        count.opened += 1U;
    }
    state.last_scan_ms = time_ms;
    return count;
}

// The events a reader may still produce in this read_events without
// touching the loss reserve: the caller's room and the backlog's.
[[nodiscard]] usize reader_room(const SurfaceState& state, const usize capacity, const usize written) noexcept {
    const usize backlog_size = sizeof(state.backlog) / sizeof(state.backlog[0]);
    const usize room = (capacity - written) + (backlog_size - state.backlog_count);
    const usize result = room > loss_reserve ? room - loss_reserve : 0U;
    return result;
}

// Puts one produced event where it goes: the caller's array while it has
// room, then the backlog. The backlog is never full here: the readers take
// from a device or the wake pipe only what reader_room says fits, and the
// loss reserve covers the rest, so nothing is dropped.
void deliver(SurfaceState& state, const SurfaceEvent& event, SurfaceEvent* const events, const usize capacity,
             usize& written) noexcept {
    if (written < capacity) {
        events[written] = event;
        written += 1U;
        return;
    }
    const usize backlog_size = sizeof(state.backlog) / sizeof(state.backlog[0]);
    if (state.backlog_count < backlog_size) {
        state.backlog[state.backlog_count] = event;
        state.backlog_count += 1U;
    }
}

// Ctrl+Alt+F1..F12, where the options allow switching by key: the switch
// is asked for and the key is not given to the program.
[[nodiscard]] bool switch_key(const SurfaceState& state, const SurfaceEvent& event) noexcept {
    if (!state.options.switch_keys || state.terminal < 0) return false;
    if (event.kind != SurfaceEventKind::key || event.down == 0U || event.repeat != 0U) return false;
    const u8 chord = static_cast<u8>(surface_modifier_control | surface_modifier_alt);
    if ((event.modifiers & chord) != chord) return false;
    if (event.physical_key < surface_keys::usage_f1 || event.physical_key > surface_keys::usage_f12) return false;
    const u32 number = event.physical_key - surface_keys::usage_f1 + 1U;
    if (number != state.terminal_number) (void)surface_os::switch_to(state.terminal, number);
    return true;
}

// Gives out what the tracker made, unless another terminal holds the
// screen (the events then belong to that terminal's program).
void give(SurfaceState& state, const SurfaceEvent* const produced, const usize made, SurfaceEvent* const events,
          const usize capacity, usize& written) noexcept {
    if (!state.active.load(std::memory_order_acquire)) return;
    for (usize index = 0U; index < made; ++index) {
        if (switch_key(state, produced[index])) continue;
        deliver(state, produced[index], events, capacity, written);
    }
}

void read_device(SurfaceState& state, const u32 index, const u64 time_ms, SurfaceEvent* const events,
                 const usize capacity, usize& written) noexcept {
    const usize record_bytes = state.layout.record_bytes;
    for (usize round = 0U; round < reads_per_device_max; ++round) {
        // Only the records whose events surely fit are read; the rest stay
        // queued in the device for the next read_events.
        const usize fitting = reader_room(state, capacity, written) / surface_input::events_per_input_max;
        const usize records = fitting < events_per_read ? fitting : events_per_read;
        if (records == 0U) return;
        Byte raw[events_per_read * record_bytes_max];
        // stxc-wait: peer the event device is opened O_NONBLOCK: never blocks
        const ssize_t got = ::read(state.inputs[index], raw, records * record_bytes);
        if (got < 0) {
            if (errno != EAGAIN && errno != EINTR) {
                // Unplugged: its contacts end here.
                SurfaceEvent lost[surface_input::slots_max];
                const usize made = state.tracker.lose_device(index, time_ms, lost);
                give(state, lost, made, events, capacity, written);
                close_input(state, index);
            }
            return;
        }
        surface_input::RawEvent decoded[events_per_read];
        const usize count = surface_input::decode_events(raw, static_cast<usize>(got), state.layout, decoded,
                                                         events_per_read);
        for (usize item = 0U; item < count; ++item) {
            SurfaceEvent produced[surface_input::events_per_input_max];
            const usize made = state.tracker.feed(index, decoded[item], time_ms, produced);
            give(state, produced, made, events, capacity, written);
        }
        if (count < records) return;
    }
}

void drain_terminal(const SurfaceState& state) noexcept {
    for (usize round = 0U; round < reads_per_device_max; ++round) {
        char discard[256];
        // stxc-wait: peer the terminal is opened O_NONBLOCK: never blocks
        const ssize_t got = ::read(state.terminal, discard, sizeof(discard));
        if (got <= 0 || static_cast<usize>(got) < sizeof(discard)) return;
    }
}

[[nodiscard]] SurfaceEvent plain_event(const SurfaceEventKind kind, const u64 time_ms) noexcept {
    SurfaceEvent event{};
    event.kind = kind;
    event.time_ms = time_ms;
    return event;
}

// A switch away: present stops, the switch is let go once no present is
// copying, and the program hears it lost the screen.
void release_screen(SurfaceState& state, const u64 time_ms, SurfaceEvent* const events, const usize capacity,
                    usize& written) noexcept {
    if (!state.active.load(std::memory_order_seq_cst)) return;
    state.active.store(false, std::memory_order_seq_cst);
    for (u32 turn = 0U; turn < release_wait_turns && state.presenting.load(std::memory_order_seq_cst); ++turn) {
        const struct timespec turn_length{0, 1000000L};
        (void)nanosleep(&turn_length, nullptr);
    }
    (void)surface_os::release_display(state.terminal);
    SurfaceEvent lost = plain_event(SurfaceEventKind::activation, time_ms);
    lost.down = 0U;
    deliver(state, lost, events, capacity, written);
}

// The switch back: answered, every page written whole by the next present,
// and the program asked to compose everything.
void acquire_screen(SurfaceState& state, const u64 time_ms, SurfaceEvent* const events, const usize capacity,
                    usize& written) noexcept {
    (void)surface_os::acquire_display(state.terminal);
    if (state.active.load(std::memory_order_seq_cst)) return;
    state.repaint_requested.store(true, std::memory_order_release);
    state.active.store(true, std::memory_order_seq_cst);
    SurfaceEvent regained = plain_event(SurfaceEventKind::activation, time_ms);
    regained.down = 1U;
    deliver(state, regained, events, capacity, written);
}

void read_wake(SurfaceState& state, const u64 time_ms, SurfaceEvent* const events, const usize capacity,
               usize& written) noexcept {
    for (usize round = 0U; round < reads_per_device_max; ++round) {
        // A letter makes at most one event; the rest stay in the pipe.
        const usize fitting = reader_room(state, capacity, written);
        char letters[64];
        const usize asked = fitting < sizeof(letters) ? fitting : sizeof(letters);
        if (asked == 0U) return;
        // stxc-wait: peer the wake pipe is non-blocking (O_NONBLOCK): never blocks
        const ssize_t got = ::read(state.wake_read, letters, asked);
        if (got <= 0) return;
        for (ssize_t index = 0; index < got; ++index) {
            switch (letters[index]) {
            case 'R':
                release_screen(state, time_ms, events, capacity, written);
                break;
            case 'A':
                acquire_screen(state, time_ms, events, capacity, written);
                break;
            case 'T': {
                const SurfaceEvent ending = plain_event(SurfaceEventKind::close, time_ms);
                deliver(state, ending, events, capacity, written);
                break;
            }
            default:
                // Nothing else is written to the pipe.
                break;
            }
        }
        if (static_cast<usize>(got) < asked) return;
    }
}

// Makes the wake pipe: both ends close-on-exec, both non-blocking (the
// signal handler never waits on a full pipe, the reader never waits on an
// empty one). Returns 0 or the errno.
[[nodiscard]] int make_wake_pipe(SurfaceState& state) noexcept {
    int ends[2] = {-1, -1};
    if (::pipe(ends) != 0) return errno;
    state.wake_read = ends[0];
    state.wake_write = ends[1];
    for (usize index = 0U; index < 2U; ++index) {
        const int flags = ::fcntl(ends[index], F_GETFL);
        if (flags < 0 || ::fcntl(ends[index], F_SETFL, flags | O_NONBLOCK) != 0 ||
            ::fcntl(ends[index], F_SETFD, FD_CLOEXEC) != 0) {
            return errno;
        }
    }
    return 0;
}

[[nodiscard]] OperationResult<SurfaceState*> fail(SurfaceState& state, const ErrorRecord& record) noexcept {
    undo_open(state);
    return OperationResult<SurfaceState*>::failure(record);
}

[[nodiscard]] surface_blit::FramebufferFormat format_of(const u32 pixel_bytes, const SurfacePixelOrder order) noexcept {
    if (pixel_bytes == 2U) return surface_blit::FramebufferFormat::rgb565;
    if (order == SurfacePixelOrder::rgbx) return surface_blit::FramebufferFormat::rgbx8888;
    return surface_blit::FramebufferFormat::bgrx8888;
}

} // namespace

OperationResult<detail::SurfaceState*> open(const SurfaceOptions& options) noexcept {
    SurfaceState& state = surface_state;
    for (u32 index = 0U; index < surface_input::devices_max; ++index) state.inputs[index] = -1;
    state.options = options;
    end_requests.store(0U, std::memory_order_release);
    // The framebuffer.
    const int framebuffer = ::open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (framebuffer < 0) return fail(state, errno_record("stxlib.surface.open.framebuffer", errno));
    state.framebuffer = framebuffer;
    surface_os::FramebufferGeometry geometry{};
    surface_os::FramebufferSaved framebuffer_saved{};
    const int described =
        surface_os::describe_framebuffer(framebuffer, options.page_flip ? 2U : 1U, geometry, framebuffer_saved);
    if (described == surface_os::unsupported_format) {
        return fail(state, host_failure::record(ErrorKind::unsupported, "stxlib.surface.open.framebuffer",
                                                HostCode::invalid_value));
    }
    if (described != 0) return fail(state, errno_record("stxlib.surface.open.framebuffer", described));
    // From here the mode may differ from what it was: the restore is armed.
    surface_state.framebuffer_saved = framebuffer_saved;
    signal_framebuffer.store(framebuffer, std::memory_order_release);
    signal_terminal.store(-1, std::memory_order_release);
    restore_armed.store(true, std::memory_order_release);
    const usize pixel_bytes = geometry.pixel_bytes;
    const bool fits = geometry.width > 0U && geometry.height > 0U && geometry.width <= side_max &&
                      geometry.height <= side_max && (geometry.pages == 1U || geometry.pages == 2U) &&
                      (pixel_bytes == 2U || pixel_bytes == 4U) &&
                      geometry.row_bytes >= static_cast<usize>(geometry.width) * pixel_bytes &&
                      geometry.map_bytes >= geometry.row_bytes * geometry.height * geometry.pages;
    if (!fits) {
        return fail(state, host_failure::record(ErrorKind::unsupported, "stxlib.surface.open.framebuffer",
                                                HostCode::invalid_value));
    }
    state.geometry = geometry;
    // Unreported (fbd): RGBX, the Raspberry Pi firmware's order.
    SurfacePixelOrder order = SurfacePixelOrder::rgbx;
    if (geometry.reported_order != SurfacePixelOrder::automatic) order = geometry.reported_order;
    if (options.pixel_order != SurfacePixelOrder::automatic) order = options.pixel_order;
    state.order = order;
    state.format = format_of(geometry.pixel_bytes, order);
    Byte* screen = nullptr;
    const int mapped = surface_os::map_framebuffer(framebuffer, geometry.map_bytes, screen);
    if (mapped != 0) return fail(state, errno_record("stxlib.surface.open.framebuffer", mapped));
    state.screen = screen;
    state.screen_bytes = geometry.map_bytes;
    // The shadow pixels, from STXlib's allocator.
    const usize shadow_bytes = static_cast<usize>(geometry.width) * 4U * geometry.height;
    void* const shadow = memory::allocate(shadow_bytes, 64U);
    if (shadow == nullptr) {
        return fail(state, host_failure::record(ErrorKind::out_of_memory, "stxlib.surface.open", HostCode::none));
    }
    state.shadow = static_cast<Byte*>(shadow);
    state.shadow_bytes = shadow_bytes;
    std::memset(state.shadow, 0, shadow_bytes);
    // The wake pipe and the signals, before the terminal sends any.
    const int piped = make_wake_pipe(state);
    if (piped != 0) return fail(state, errno_record("stxlib.surface.open", piped));
    signal_wake.store(state.wake_write, std::memory_order_release);
    install_signals(state);
    // The terminal on the screen. A system without virtual terminals (no
    // node) runs without one: there is nothing to switch or put back.
    u32 number = 0U;
    const int terminal = surface_os::open_active_terminal(number);
    if (terminal < 0) {
        const int code = -terminal;
        if (code != ENOENT && code != ENXIO && code != ENODEV) {
            return fail(state, errno_record("stxlib.surface.open.terminal", code));
        }
    } else {
        state.terminal = terminal;
        state.terminal_number = number;
        surface_os::TerminalSaved terminal_saved{};
        const int taken = surface_os::take_terminal(terminal, release_signal, acquire_signal, terminal_saved);
        if (taken != 0) return fail(state, errno_record("stxlib.surface.open.terminal", taken));
        surface_state.terminal_saved = terminal_saved;
        signal_terminal.store(terminal, std::memory_order_release);
        state.terminal_taken = true;
    }
    // Input.
    state.layout = surface_os::event_layout();
    if (state.layout.record_bytes > record_bytes_max) {
        return fail(state, host_failure::record(ErrorKind::unsupported, "stxlib.surface.open.input",
                                                HostCode::invalid_value));
    }
    state.width = geometry.width;
    state.height = geometry.height;
    state.tracker = surface_input::Tracker(geometry.width, geometry.height);
    const ScanCount scanned = scan_inputs(state, now_ms());
    if (scanned.opened == 0U) {
        const ErrorKind kind = scanned.refused != 0U ? ErrorKind::permission_denied : ErrorKind::not_found;
        return fail(state, host_failure::record(kind, "stxlib.surface.open.input", HostCode::none));
    }
    if (!exit_hook_registered.load(std::memory_order_acquire)) {
        exit_hook_registered.store(std::atexit(&restore_at_exit) == 0, std::memory_order_release);
    }
    state.graphics = false;
    state.shown_page = 0U;
    state.whole_pending = true;
    state.previous_count = 0U;
    state.repaint_requested.store(false, std::memory_order_release);
    state.backlog_count = 0U;
    state.backlog_next = 0U;
    state.active.store(true, std::memory_order_seq_cst);
    return OperationResult<SurfaceState*>::success(&state);
}

void close(detail::SurfaceState* const state) noexcept {
    if (state != nullptr) undo_open(*state);
}

u32 width(const detail::SurfaceState* const state) noexcept { return (*state).width; }

u32 height(const detail::SurfaceState* const state) noexcept { return (*state).height; }

SurfaceDescription describe(const detail::SurfaceState* const state) noexcept {
    const SurfaceState& surface = *state;
    const bool wide = surface.geometry.pixel_bytes == 4U;
    const SurfaceDescription description{surface.width,
                                         surface.height,
                                         surface.geometry.pixel_bytes,
                                         wide ? surface.order : SurfacePixelOrder::automatic,
                                         wide && surface.geometry.reported_order != SurfacePixelOrder::automatic,
                                         surface.geometry.pages};
    return description;
}

SurfacePixels pixels(const detail::SurfaceState* const state) noexcept {
    const SurfacePixels result{(*state).shadow, static_cast<usize>((*state).width) * 4U, (*state).width,
                               (*state).height};
    return result;
}

OperationResult<SurfacePresent> present(detail::SurfaceState* const state, const SurfaceRect* const rects,
                                        const usize count) noexcept {
    SurfaceState& surface = *state;
    surface.presenting.store(true, std::memory_order_seq_cst);
    if (!surface.active.load(std::memory_order_seq_cst)) {
        surface.presenting.store(false, std::memory_order_seq_cst);
        return OperationResult<SurfacePresent>::success(SurfacePresent::inactive);
    }
    // The first present takes the screen: graphics mode, then the whole
    // first frame at once.
    if (!surface.graphics) {
        if (surface.terminal >= 0) {
            const int entered = surface_os::enter_graphics(surface.terminal);
            if (entered != 0) {
                surface.presenting.store(false, std::memory_order_seq_cst);
                return OperationResult<SurfacePresent>::failure(errno_record("stxlib.surface.present", entered));
            }
        }
        surface.graphics = true;
        surface.whole_pending = true;
    }
    if (surface.repaint_requested.exchange(false, std::memory_order_acq_rel)) surface.whole_pending = true;
    const surface_blit::RowBand whole{0U, surface.height, 0U, surface.width};
    const bool flipping = surface.geometry.pages == 2U;
    surface_blit::RowBand bands[detail::surface_bands_max];
    usize band_count = 1U;
    bands[0] = whole;
    if (!surface.whole_pending) {
        // The hidden page lacks the last frame's damage as well as this one's.
        const usize carried = flipping ? surface.previous_count : 0U;
        band_count = surface_blit::plan_rows(rects, count, surface.previous, carried, bands, detail::surface_bands_max);
    }
    // With two pages, the hidden one; with one, the page shown (page 0,
    // or the page a failed pan left on the screen).
    const u32 page = flipping ? 1U - surface.shown_page : surface.shown_page;
    const usize page_offset = static_cast<usize>(page) * surface.height * surface.geometry.row_bytes;
    const surface_blit::FramebufferView view{surface.screen + page_offset, surface.geometry.row_bytes, surface.width,
                                             surface.height, surface.format};
    surface_blit::copy_bands(pixels(state), view, bands, band_count);
    if (flipping) {
        const int shown = surface_os::show_page(surface.framebuffer, surface.geometry, page);
        if (shown != 0) {
            // The device stopped panning: from now on one page, the one
            // still shown, written whole by the next present (the damage is
            // kept: failed).
            surface.geometry.pages = 1U;
            surface.whole_pending = true;
            surface.presenting.store(false, std::memory_order_seq_cst);
            return OperationResult<SurfacePresent>::failure(errno_record("stxlib.surface.present", shown));
        }
        surface.shown_page = page;
        if (surface.whole_pending) {
            surface.previous[0] = whole;
            surface.previous_count = 1U;
        } else {
            surface.previous_count =
                surface_blit::plan_rows(rects, count, nullptr, 0U, surface.previous, detail::surface_bands_max);
        }
    }
    surface.whole_pending = false;
    surface.presenting.store(false, std::memory_order_seq_cst);
    return OperationResult<SurfacePresent>::success(SurfacePresent::presented);
}

OperationResult<usize> read_events(detail::SurfaceState* const state, SurfaceEvent* const events, const usize capacity,
                                   const i64 wait_ms) noexcept {
    SurfaceState& surface = *state;
    usize written = 0U;
    while (surface.backlog_next < surface.backlog_count && written < capacity) {
        events[written] = surface.backlog[surface.backlog_next];
        surface.backlog_next += 1U;
        written += 1U;
    }
    if (surface.backlog_next == surface.backlog_count) {
        surface.backlog_count = 0U;
        surface.backlog_next = 0U;
    }
    // Nothing is read for a caller with no room: the devices keep their
    // events until it asks with some.
    if (written != 0U || capacity == 0U) return OperationResult<usize>::success(written);
    const u64 started = now_ms();
    for (;;) {
        struct pollfd watched[surface_input::devices_max + 2U]{};
        u32 owners[surface_input::devices_max + 2U]{};
        constexpr u32 owner_terminal = surface_input::devices_max;
        constexpr u32 owner_wake = surface_input::devices_max + 1U;
        nfds_t watched_count = 0U;
        for (u32 index = 0U; index < surface_input::devices_max; ++index) {
            if (surface.inputs[index] < 0) continue;
            watched[watched_count].fd = surface.inputs[index];
            watched[watched_count].events = POLLIN;
            owners[watched_count] = index;
            watched_count += 1U;
        }
        if (surface.terminal >= 0) {
            watched[watched_count].fd = surface.terminal;
            watched[watched_count].events = POLLIN;
            owners[watched_count] = owner_terminal;
            watched_count += 1U;
        }
        watched[watched_count].fd = surface.wake_read;
        watched[watched_count].events = POLLIN;
        owners[watched_count] = owner_wake;
        watched_count += 1U;
        // Wait for the caller's time, but no longer than the next look for
        // devices.
        const u64 now = now_ms();
        const u64 since_scan = now - surface.last_scan_ms;
        const u64 until_scan = since_scan >= scan_interval_ms ? 0U : scan_interval_ms - since_scan;
        u64 timeout = until_scan;
        if (wait_ms >= 0) {
            const u64 waited = now - started;
            const u64 asked = static_cast<u64>(wait_ms);
            const u64 left = waited >= asked ? 0U : asked - waited;
            if (left < timeout) timeout = left;
        }
        const int ready = poll(watched, watched_count, timeout > static_cast<u64>(INT_MAX) ? INT_MAX
                                                                                          : static_cast<int>(timeout));
        const u64 time_ms = now_ms();
        if (ready > 0) {
            for (nfds_t item = 0U; item < watched_count; ++item) {
                if ((watched[item].revents & (POLLIN | POLLHUP | POLLERR)) == 0) continue;
                if (owners[item] == owner_wake) {
                    read_wake(surface, time_ms, events, capacity, written);
                } else if (owners[item] == owner_terminal) {
                    drain_terminal(surface);
                } else {
                    read_device(surface, owners[item], time_ms, events, capacity, written);
                }
            }
        }
        if (time_ms - surface.last_scan_ms >= scan_interval_ms) (void)scan_inputs(surface, time_ms);
        if (written != 0U) return OperationResult<usize>::success(written);
        if (wait_ms >= 0 && time_ms - started >= static_cast<u64>(wait_ms)) {
            return OperationResult<usize>::success(0U);
        }
    }
}

} // namespace stxlib::surface_backend
