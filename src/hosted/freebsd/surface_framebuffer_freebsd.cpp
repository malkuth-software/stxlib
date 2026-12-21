// The framebuffer surface's FreeBSD calls (surface_framebuffer_os.hpp):
// fbd(4) under vt(4) (sys/fbio.h), vt's terminal ioctls (sys/consio.h,
// sys/kbio.h) and evdev(4) (dev/evdev/input.h). fbd has one page (no
// panning: present copies into the page shown, from the shadow pixels) and
// reports only the depth, not the channel order (the caller's
// SurfaceOptions::pixel_order). The keyboard goes raw (K_RAW), so vt
// neither types into the terminal nor switches it by key; what vt still
// queues on the terminal is read and dropped by the shared code.

#include "hosted/surface_framebuffer_os.hpp"

#include <cerrno>
#include <cstddef>
#include <cstring>

#include <dev/evdev/input.h>
#include <fcntl.h>
#include <sys/consio.h>
#include <sys/fbio.h>
#include <sys/ioctl.h>
#include <sys/kbio.h>
#include <sys/mman.h>
#include <unistd.h>

namespace stxlib::surface_os {

namespace {

static_assert(sizeof(struct vt_mode) <= sizeof(SavedBytes::bytes) && alignof(struct vt_mode) <= 8U,
              "a saved vt_mode fits SavedBytes");
static_assert(offsetof(struct input_event, code) == offsetof(struct input_event, type) + 2U &&
                  offsetof(struct input_event, value) == offsetof(struct input_event, type) + 4U,
              "type, code and value follow each other, as EventLayout reads them");

// vt names its terminals ttyv0..ttyv9, ttyva..: the index in lowercase hex.
void terminal_path(const u32 index, char (&path)[24]) noexcept {
    const char prefix[] = "/dev/ttyv";
    const char digits[] = "0123456789abcdef";
    usize at = 0U;
    for (; prefix[at] != '\0'; ++at) path[at] = prefix[at];
    if (index >= 16U) {
        path[at] = digits[(index / 16U) % 16U];
        at += 1U;
    }
    path[at] = digits[index % 16U];
    path[at + 1U] = '\0';
}

[[nodiscard]] surface_input::AxisRange axis_range(const int device, const unsigned int axis) noexcept {
    struct input_absinfo info{};
    surface_input::AxisRange range{0, 0};
    if (ioctl(device, EVIOCGABS(axis), &info) == 0) {
        range.minimum = info.minimum;
        range.maximum = info.maximum;
    }
    return range;
}

// Bit `bit` of an evdev bit array read as bytes (bit b in byte b / 8, the
// layout on the little-endian hosts the surface runs on).
[[nodiscard]] bool bit_set(const Byte* const bits, const usize bytes, const usize bit) noexcept {
    if (bit / 8U >= bytes) return false;
    return (static_cast<u32>(bits[bit / 8U]) & (1U << (bit % 8U))) != 0U;
}

} // namespace

int describe_framebuffer(const int device, const u32 want_pages, FramebufferGeometry& geometry,
                         FramebufferSaved& saved) noexcept {
    (void)want_pages;
    struct fbtype type{};
    if (ioctl(device, FBIOGTYPE, &type) != 0) return errno;
    u_int stride = 0U;
    if (ioctl(device, FBIO_GETLINEWIDTH, &stride) != 0) return errno;
    u32 pixel_bytes = 0U;
    if (type.fb_depth == 32) pixel_bytes = 4U;
    if (type.fb_depth == 16) pixel_bytes = 2U;
    if (pixel_bytes == 0U || type.fb_width <= 0 || type.fb_height <= 0) return unsupported_format;
    const u32 width = static_cast<u32>(type.fb_width);
    const u32 height = static_cast<u32>(type.fb_height);
    // The rows the stride gives lie within the memory the driver maps
    // (fbd's mmap refuses any page at or past fb_size).
    if (type.fb_size <= 0 || static_cast<usize>(stride) * height > static_cast<usize>(type.fb_size)) {
        return unsupported_format;
    }
    const FramebufferGeometry found{width,
                                    height,
                                    static_cast<usize>(stride),
                                    static_cast<usize>(stride) * height,
                                    pixel_bytes,
                                    SurfacePixelOrder::automatic,
                                    1U};
    geometry = found;
    // Nothing of the mode is changed.
    std::memset(&saved, 0, sizeof(saved));
    saved.changed = false;
    return 0;
}

int map_framebuffer(const int device, const usize bytes, Byte*& screen) noexcept {
    void* const mapped = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NOCORE, device, 0);
    if (mapped == MAP_FAILED) return errno;
    if (minherit(mapped, bytes, INHERIT_NONE) != 0) {
        const int failed = errno;
        (void)munmap(mapped, bytes);
        return failed;
    }
    screen = static_cast<Byte*>(mapped);
    return 0;
}

int show_page(const int device, const FramebufferGeometry& geometry, const u32 page) noexcept {
    (void)device;
    (void)geometry;
    (void)page;
    // fbd has one page; present never asks.
    return ENODEV;
}

void restore_framebuffer(const int device, const FramebufferSaved& saved) noexcept {
    (void)device;
    (void)saved;
}

int open_active_terminal(u32& number) noexcept {
    const int first = ::open("/dev/ttyv0", O_RDWR | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    if (first < 0) return -errno;
    int active = 1;
    if (ioctl(first, VT_GETACTIVE, &active) != 0 || active <= 1) {
        number = 1U;
        return first;
    }
    char path[24] = {};
    terminal_path(static_cast<u32>(active - 1), path);
    const int terminal = ::open(path, O_RDWR | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    if (terminal < 0) {
        const int code = errno;
        (void)::close(first);
        return -code;
    }
    (void)::close(first);
    number = static_cast<u32>(active);
    return terminal;
}

int take_terminal(const int terminal, const int release_signal, const int acquire_signal,
                  TerminalSaved& saved) noexcept {
    int keyboard_mode = K_XLATE;
    if (ioctl(terminal, KDGKBMODE, &keyboard_mode) != 0) return errno;
    struct vt_mode switching{};
    if (ioctl(terminal, VT_GETMODE, &switching) != 0) return errno;
    if (ioctl(terminal, KDSKBMODE, K_RAW) != 0) return errno;
    struct vt_mode process{};
    process.mode = VT_PROCESS;
    process.waitv = 0;
    process.relsig = static_cast<short>(release_signal);
    process.acqsig = static_cast<short>(acquire_signal);
    // vt checks every signal of a process mode, the unused one too.
    process.frsig = static_cast<short>(release_signal);
    if (ioctl(terminal, VT_SETMODE, &process) != 0) {
        const int code = errno;
        (void)ioctl(terminal, KDSKBMODE, keyboard_mode);
        return code;
    }
    saved.keyboard_mode = keyboard_mode;
    std::memset(saved.switching.bytes, 0, sizeof(saved.switching.bytes));
    std::memcpy(saved.switching.bytes, &switching, sizeof(switching));
    return 0;
}

int enter_graphics(const int terminal) noexcept {
    if (ioctl(terminal, KDSETMODE, KD_GRAPHICS) != 0) return errno;
    return 0;
}

void restore_terminal(const int terminal, const TerminalSaved& saved) noexcept {
    struct vt_mode switching{};
    std::memcpy(&switching, saved.switching.bytes, sizeof(switching));
    (void)ioctl(terminal, VT_SETMODE, &switching);
    (void)ioctl(terminal, KDSKBMODE, saved.keyboard_mode);
    (void)ioctl(terminal, KDSETMODE, KD_TEXT);
}

int release_display(const int terminal) noexcept {
    if (ioctl(terminal, VT_RELDISP, VT_TRUE) != 0) return errno;
    return 0;
}

int acquire_display(const int terminal) noexcept {
    if (ioctl(terminal, VT_RELDISP, VT_ACKACQ) != 0) return errno;
    return 0;
}

int switch_to(const int terminal, const u32 number) noexcept {
    if (ioctl(terminal, VT_ACTIVATE, static_cast<int>(number)) != 0) return errno;
    return 0;
}

surface_input::EventLayout event_layout() noexcept {
    const surface_input::EventLayout layout{sizeof(struct input_event), offsetof(struct input_event, type)};
    return layout;
}

surface_input::DeviceAxes probe_device(const int device) noexcept {
    surface_input::DeviceAxes axes{};
    axes.x = axis_range(device, ABS_X);
    axes.y = axis_range(device, ABS_Y);
    Byte absolute[(ABS_CNT + 7) / 8] = {};
    Byte properties[(INPUT_PROP_CNT + 7) / 8] = {};
    const bool has_axes = ioctl(device, EVIOCGBIT(EV_ABS, sizeof(absolute)), absolute) >= 0;
    const bool has_properties = ioctl(device, EVIOCGPROP(sizeof(properties)), properties) >= 0;
    const bool positions = has_axes && bit_set(absolute, sizeof(absolute), ABS_MT_POSITION_X) &&
                           bit_set(absolute, sizeof(absolute), ABS_MT_POSITION_Y);
    const bool direct = has_properties && bit_set(properties, sizeof(properties), INPUT_PROP_DIRECT);
    if (positions && direct) {
        axes.mt_x = axis_range(device, ABS_MT_POSITION_X);
        axes.mt_y = axis_range(device, ABS_MT_POSITION_Y);
        axes.multitouch = true;
    }
    return axes;
}

} // namespace stxlib::surface_os
