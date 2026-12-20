#pragma once

// The display surface (Capability::display_surface; owner decision
// 2026-11-15, "A surface interface for the appliance", in 1.0; owner
// 2026-12-19, one framebuffer host for FreeBSD and Linux): one surface of
// pixels, its input as events, and a present call, for a program that owns
// the screen (the appliance's foreground target, a kiosk, a console
// program). GUI.Forms' framebuffer host drives it (GUI.Forms
// src/host/framebuffer/framebuffer_host.hpp, a SurfaceHost of its
// single-surface window manager). Underneath are the interfaces both
// systems share (hosted/posix/surface_framebuffer.cpp), with the system
// calls that differ in a thin file per system
// (hosted/freebsd/surface_framebuffer_freebsd.cpp,
// hosted/linux/surface_framebuffer_linux.cpp):
// - the framebuffer device (FreeBSD's fbd(4) under vt(4), Linux's fbdev),
//   /dev/fb0, mapped shared. It is the one display interface both systems
//   have on every board: FreeBSD has no DRM driver on the Raspberry Pi 4 or
//   on UEFI GOP framebuffers, and Linux keeps fbdev (the DRM drivers' fbdev
//   emulation included). DRM dumb buffers would be Linux's alone.
// - the virtual terminal (vt(4) /dev/ttyv*, Linux /dev/tty*): graphics
//   mode, the keyboard off the terminal, and terminal switches in process
//   mode (VT_SETMODE VT_PROCESS), acknowledged in read_events;
// - evdev (FreeBSD evdev(4), Linux input) at /dev/input/event*: keyboards,
//   mice, tablets and multitouch screens (protocol B).
//
// How a GUI.Forms SurfaceHost maps onto it:
// - start(): open_surface(options); the extent is width() by height()
//   device pixels at scale 1.
// - acquire_surface(w, h): pixels() when w and h are the screen's; the
//   screen's size never changes, so another size gets null pixels.
// - SurfaceView: SurfacePixels has the same four fields, BGRA8,
//   premultiplied; the screen is opaque, so alpha is ignored.
// - present(damage): present(); SurfacePresent::presented and inactive are
//   SurfacePresentResult::presented and inactive; a failure is ::failed.
//   Nothing is ever pending: the copy is done when present returns.
// - input(): a thread of the host calls read_events and posts one
//   SurfaceInputRecord per event: pointer, wheel, key, text, activation,
//   touch and close map to SurfaceInputKind pointer, wheel, key, text,
//   activation, touch and close, with the values below chosen to be
//   GUI.Forms' own (SurfacePointerAction, PointerButton and Modifier in
//   input_events.hpp, the HID usage of physical_key).
// - draws_cursor(): false; the manager draws the pointer.
// - want_frames: the host's own timer; the framebuffer reports no display
//   frames.
//
// The first present takes the screen (owner rule: paint the first frame
// before showing anything): until then the terminal keeps its text, and the
// first present copies the whole surface, so the screen goes from the
// terminal's text to the first frame with nothing between. Every later
// present copies only the damaged rows (surface_blit::plan_rows). Where the
// device has room for two pages (Linux, a virtual height of twice the
// visible one), present writes the hidden page and pans to it; fbd(4) has
// one page, and the shadow pixels are the second buffer.
//
// Threads: read_events on one thread, present on one thread (the two may
// differ: they share the activity flags only). One Surface per process: a
// second open fails with HostCode::busy while the first is open.
//
// Failures (ErrorRecord, capabilities.hpp "Failures"); the operation names
// the resource:
// - open_surface: unsupported where the host has no framebuffer surface
//   (every family but FreeBSD's and Linux's) or the framebuffer's pixel
//   format is not one present() converts to (32-bit BGRX or RGBX, 16-bit
//   RGB565), operation stxlib.surface.open.framebuffer; not_found when
//   /dev/fb0 is absent; permission_denied when the process may not open it
//   (on the appliance: it is not the foreground target); for the terminal
//   (stxlib.surface.open.terminal) the same kinds; for input
//   (stxlib.surface.open.input) not_found when no event device opens, or
//   permission_denied when one exists but none may be opened;
//   limit_exceeded with HostCode::busy for a second surface; out_of_memory
//   when the shadow pixels cannot be allocated; io_failure with the host's
//   code otherwise.
// - present: invalid_argument for a rectangle outside the surface (nothing
//   is copied); disposed when the surface is closed.
// - read_events: disposed when the surface is closed; invalid_argument for
//   no room or a wait below -1. An input device that fails (unplugged) is
//   left out until it appears again (devices are looked for again every two
//   seconds of waiting).
//
// What a failure leaves behind: open_surface leaves the screen and the
// terminal as they were. close (or the destructor) puts back the
// terminal's text mode, keyboard mode and switching mode before it
// releases the pixels. The terminal is also put back on the crash path
// (SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP: put back, then the
// signal goes on to the handler installed before), at process exit
// (atexit), and on a second request to end (SIGTERM, SIGINT, SIGHUP; the
// first is a close event). SIGKILL leaves the terminal in graphics mode:
// the next open sets the modes again (they are set, not toggled), or the
// console's own tools reset it.
//
// Signals: the surface takes SIGUSR1 (a terminal switch away) and SIGUSR2
// (the switch back) while it is open, and SIGTERM, SIGINT and SIGHUP; their
// handlers before the open are put back by close.

#include "stxlib/result.hpp"
#include "stxlib/types.hpp"

namespace stxlib {

namespace detail {
struct SurfaceState;
}

// The surface's pixels: `height` rows of `width` BGRA8 pixels, `row_bytes`
// apart (at least width * 4), owned by the Surface. They keep what the
// caller wrote until the Surface closes.
struct SurfacePixels final {
    Byte* pixels;
    usize row_bytes;
    u32 width;
    u32 height;
};

// A rectangle of device pixels, x and y from the top left.
struct SurfaceRect final {
    u32 x;
    u32 y;
    u32 width;
    u32 height;
};

enum class SurfacePresent : u8 {
    // The rectangles are on the screen.
    presented = 0,
    // Another terminal holds the screen (a switch away): nothing was shown;
    // compose again after the next activation event.
    inactive = 1,
};

enum class SurfaceEventKind : u8 {
    pointer = 0,
    wheel = 1,
    key = 2,
    text = 3,
    activation = 4,
    // A touch contact of a multitouch screen (evdev protocol B).
    touch = 5,
    // The process was asked to end (SIGTERM, SIGINT, SIGHUP): close the
    // program's windows. A second request ends the process at once, the
    // terminal put back.
    close = 6,
};

// GUI.Forms' SurfacePointerAction values (move 0, down 1, up 2, cancel 5).
enum class SurfacePointerAction : u8 {
    move = 0,
    down = 1,
    up = 2,
    // A touch contact the device lost (evdev SYN_DROPPED): it ends without a
    // lift.
    cancel = 5,
};

// GUI.Forms' PointerButton order.
enum class SurfaceButton : u8 {
    none = 0,
    primary = 1,
    secondary = 2,
    middle = 3,
};

// Modifier bits, as gui_forms::Modifier.
inline constexpr u8 surface_modifier_shift = 1U;
inline constexpr u8 surface_modifier_control = 2U;
inline constexpr u8 surface_modifier_alt = 4U;
inline constexpr u8 surface_modifier_meta = 8U;

// One input event. Fields a kind does not use are zero.
// - pointer: action, button (down and up), x and y (device pixels, within
//   the surface), modifiers.
// - wheel: wheel_x and wheel_y in lines, positive up and left (GUI.Forms'
//   sign), x and y where the pointer is, modifiers.
// - key: down, repeat, physical_key (USB HID usage, page 0x07; 0 for a key
//   without one), scan_code (the evdev code), modifiers after the event.
// - text: text_length (1) bytes of UTF-8 in text: the US layout's character
//   for the key pressed just before it.
// - activation: down 1 when the surface holds the screen again (compose
//   everything), 0 when it lost it (a terminal switch away).
// - touch: action (down, move, up, cancel), contact (the contact's
//   identity while it lasts: device and slot, never reused while the
//   contact is down), x and y (device pixels, within the surface),
//   modifiers. Only the reported point is given: the contact's size, shape
//   and pressure are never read (GUI.Forms' touch rule: the finger size is
//   fixed, never the host's contact size).
// - close: nothing else.
// time_ms is the interval clock (clocks.hpp) in milliseconds when the
// event was read.
struct SurfaceEvent final {
    SurfaceEventKind kind;
    SurfacePointerAction action;
    SurfaceButton button;
    u8 modifiers;
    u8 down;
    u8 repeat;
    u8 text_length;
    Byte text[4];
    u32 physical_key;
    u32 scan_code;
    i32 x;
    i32 y;
    i32 wheel_x;
    i32 wheel_y;
    u32 contact;
    u64 time_ms;
};

// The channel order of a 32-bit framebuffer: blue in the lowest byte
// (BGRX, UEFI GOP's PixelBlueGreenRedReserved8BitPerColor, most fbdev
// drivers) or red (RGBX, the Raspberry Pi firmware's framebuffer when
// FreeBSD's bcm2835 driver reports "fbswap: 1"). Linux reports it
// (fb_var_screeninfo's offsets); fbd(4) reports only the depth, so on
// FreeBSD the caller names it, RGBX when automatic (the Raspberry Pi's
// firmware framebuffer, the board the surface runs on there; an x86
// machine's UEFI framebuffer under FreeBSD is BGRX and names it).
enum class SurfacePixelOrder : u8 {
    automatic = 0,
    bgrx = 1,
    rgbx = 2,
};

struct SurfaceOptions final {
    // Where the device does not report the order, this one is used;
    // automatic is RGBX there. Where it does, a named order overrides it.
    SurfacePixelOrder pixel_order{SurfacePixelOrder::automatic};
    // Present into a hidden page and pan to it where the device has room
    // for two (Linux fbdev's virtual height); off, or where it has none,
    // present copies into the one visible page.
    bool page_flip{true};
    // Ctrl+Alt+F1..F12 switch terminals (the surface asks vt for the
    // switch); off, no key switches, as on the appliance, where only the
    // foreground target holds the screen. A switch another process asks
    // for (vidcontrol -s, chvt) is followed either way.
    bool switch_keys{false};
};

// What open_surface found.
struct SurfaceDescription final {
    u32 width;
    u32 height;
    // 4 (BGRX or RGBX) or 2 (RGB565).
    u32 pixel_bytes;
    // The 32-bit order present writes (automatic for RGB565).
    SurfacePixelOrder order;
    // Whether the device reported the order (else the options named it).
    bool order_reported;
    // 2 when present flips pages, else 1.
    u32 pages;
};

// The open surface. Move-only; closing (or destroying) it gives the
// screen back to the terminal.
class Surface final {
public:
    Surface(Surface&& other) noexcept;
    Surface& operator=(Surface&& other) noexcept;
    Surface(const Surface&) = delete;
    Surface& operator=(const Surface&) = delete;
    ~Surface();

    [[nodiscard]] u32 width() const noexcept;
    [[nodiscard]] u32 height() const noexcept;
    // All zero after close.
    [[nodiscard]] SurfaceDescription describe() const noexcept;
    // Null pixels after close.
    [[nodiscard]] SurfacePixels pixels() const noexcept;
    // Shows `count` rectangles of the pixels (each within the surface;
    // count 0 shows nothing).
    [[nodiscard]] OperationResult<SurfacePresent> present(const SurfaceRect* rects, usize count) noexcept;
    // Reads input into `events` (at most `capacity`), waiting up to
    // `wait_ms` milliseconds for the first (0: no wait; -1: no limit).
    // Returns how many were written; 0 when the wait passed.
    [[nodiscard]] OperationResult<usize> read_events(SurfaceEvent* events, usize capacity, i64 wait_ms) noexcept;
    // Gives the screen back; idempotent.
    void close() noexcept;

private:
    friend struct open_surface_t;
    explicit Surface(detail::SurfaceState* state) noexcept;
    detail::SurfaceState* state_;
};

struct open_surface_t final {
    [[nodiscard]] OperationResult<Surface> operator()() const noexcept;
    [[nodiscard]] OperationResult<Surface> operator()(const SurfaceOptions& options) const noexcept;
};
inline constexpr open_surface_t open_surface{};

} // namespace stxlib
