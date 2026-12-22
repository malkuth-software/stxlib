#pragma once

// The calls of the framebuffer surface (posix/surface_framebuffer.cpp) that
// differ between FreeBSD and Linux, one thin file each:
// freebsd/surface_framebuffer_freebsd.cpp (fbd(4) under vt(4), sys/fbio.h,
// sys/consio.h, sys/kbio.h, dev/evdev/input.h) and
// linux/surface_framebuffer_linux.cpp (fbdev, linux/fb.h, the console's
// linux/vt.h and linux/kd.h, linux/input.h). Both systems have the same
// interfaces with different ioctl numbers and structures: a framebuffer
// device to map, a virtual terminal with graphics mode, keyboard modes and
// process-controlled switching, and evdev devices. Everything else (the
// open order, the shadow pixels, present, the signals, polling, the
// tracker) is shared.
//
// Each function returns 0 or the errno of the call that failed, unless it
// says otherwise, and changes nothing when it fails. The descriptors are
// the caller's; none is closed here except where a function says so.

#include "core/surface_input.hpp"
#include "stxlib/surface.hpp"
#include "stxlib/tracing_marks.hpp"
#include "stxlib/types.hpp"

namespace stxlib::surface_os {

// Storage for one of the system's own structures (a saved video mode, a
// saved terminal switching mode), which the shared code keeps and hands
// back whole. Each system's file checks its structure fits
// (static_assert on sizeof and alignof).
struct SavedBytes final {
    alignas(8) Byte bytes[256];
};

// The framebuffer as the device describes it. Pages are stacked: page p
// starts p * height * row_bytes into the mapping.
struct FramebufferGeometry final {
    u32 width;
    u32 height;
    usize row_bytes;
    // The mapping's length: every page.
    usize map_bytes;
    // 4 (32-bit) or 2 (RGB565).
    u32 pixel_bytes;
    // The 32-bit order where the device reports it; automatic where it
    // does not, or for RGB565.
    SurfacePixelOrder reported_order;
    // 1, or 2 when the device pans between two pages.
    u32 pages;
};

// What describe_framebuffer changed, to put back (restore_framebuffer).
struct FramebufferSaved final {
    SavedBytes mode;
    // describe_framebuffer changed the mode (Linux: the virtual height for
    // a second page); otherwise only the shown page is put back.
    bool changed;
};

// The framebuffer's depth or layout is not one present converts
// (describe_framebuffer's answer; not an errno).
inline constexpr int unsupported_format = -1;

// Reads the open framebuffer `device`; with `want_pages` 2, makes room for
// a second page where the device allows it (Linux: a virtual height of
// twice the visible one, panned by FBIOPAN_DISPLAY), keeping one page
// where it does not. `saved` receives what to put back. Returns 0, an
// errno, or unsupported_format.
[[nodiscard]] int describe_framebuffer(int device, u32 want_pages, FramebufferGeometry& geometry,
                                       FramebufferSaved& saved) noexcept;
// Shows page `page` (below geometry.pages), at the next vertical blank
// where the driver waits for one. Only called with two pages.
[[nodiscard]] int show_page(int device, const FramebufferGeometry& geometry, u32 page) noexcept;
// Maps `bytes` of the open framebuffer `device` from offset 0, shared,
// for present's stores, and seals the mapping: it is left out of a core
// dump and out of a child's address space after fork. Returns 0 with
// `screen` set, or an errno with nothing mapped.
//
// The mapping is written only by the CPU (surface_blit::copy_bands) and is
// never handed to a system call as a buffer: on FreeBSD arm64 a write(2)
// from it to a file (vn_io_fault) or of 8 KiB or more to a pipe (direct
// write) has the kernel hold its pages and copy them through the direct
// map, which does not cover the Raspberry Pi's firmware framebuffer, and
// the kernel panics (pmap_map_io_transient). The pointer never leaves
// surface_framebuffer.cpp, and the seal keeps the kernel's own readers
// (a core dump, a child) away from it.
[[nodiscard]] int map_framebuffer(int device, usize bytes, Byte*& screen) noexcept;
// Puts the device back as describe_framebuffer found it. Async-signal-safe
// (ioctl only).
STXLIB_UNTRACED void restore_framebuffer(int device, const FramebufferSaved& saved) noexcept;

// The terminal's modes before the surface took it.
struct TerminalSaved final {
    int keyboard_mode;
    SavedBytes switching;
};

// Opens the virtual terminal on the screen now (FreeBSD: VT_GETACTIVE on
// /dev/ttyv0, then that /dev/ttyvN; Linux: VT_GETSTATE on /dev/tty0, then
// that /dev/ttyN), read-write, non-blocking, not as the controlling
// terminal. Returns the descriptor, with its console number (1-based) in
// `number`, or minus the errno.
[[nodiscard]] int open_active_terminal(u32& number) noexcept;
// Saves the keyboard and switching modes into `saved`, takes the keyboard
// off the terminal (FreeBSD K_RAW, whose bytes the caller reads and drops;
// Linux K_OFF), and puts switching under the process: a switch away sends
// `release_signal` and waits for release_display, the switch back sends
// `acquire_signal` (VT_SETMODE VT_PROCESS). On failure the modes are as
// they were.
[[nodiscard]] int take_terminal(int terminal, int release_signal, int acquire_signal, TerminalSaved& saved) noexcept;
// Stops the terminal drawing its text (KDSETMODE KD_GRAPHICS).
[[nodiscard]] int enter_graphics(int terminal) noexcept;
// Puts back text mode, the keyboard mode and the switching mode.
// Async-signal-safe (ioctl only).
STXLIB_UNTRACED void restore_terminal(int terminal, const TerminalSaved& saved) noexcept;
// Lets a requested switch away go ahead (VT_RELDISP 1), or answers the
// switch back (VT_RELDISP VT_ACKACQ).
[[nodiscard]] int release_display(int terminal) noexcept;
[[nodiscard]] int acquire_display(int terminal) noexcept;
// Asks for a switch to console `number` (1-based; VT_ACTIVATE).
[[nodiscard]] int switch_to(int terminal, u32 number) noexcept;

// The system's struct input_event, from its declaration.
[[nodiscard]] surface_input::EventLayout event_layout() noexcept;
// The open event device's absolute axes: ABS_X, ABS_Y, and the multitouch
// positions where it has them (EVIOCGBIT for EV_ABS) and is a direct
// device (EVIOCGPROP INPUT_PROP_DIRECT: a touch screen, not a touchpad).
// Missing axes are {0, 0}.
[[nodiscard]] surface_input::DeviceAxes probe_device(int device) noexcept;

} // namespace stxlib::surface_os
