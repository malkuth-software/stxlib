// The framebuffer surface's Linux calls (surface_framebuffer_os.hpp):
// fbdev (linux/fb.h; a DRM driver's fbdev emulation is the same device),
// the console's terminal ioctls (linux/vt.h, linux/kd.h) and evdev
// (linux/input.h). fbdev reports the channel offsets, so the order is the
// device's; it pans (FBIOPAN_DISPLAY) between two pages where the driver
// takes a virtual height of twice the visible one and a vertical pan step,
// which describe_framebuffer asks for and restore_framebuffer gives back.
// The keyboard goes off the terminal (K_OFF): nothing typed reaches it,
// and it switches only when asked (VT_ACTIVATE).

#include "hosted/surface_framebuffer_os.hpp"

#include <cerrno>
#include <cstddef>
#include <cstring>

#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace stxlib::surface_os {

namespace {

static_assert(sizeof(struct fb_var_screeninfo) <= sizeof(SavedBytes::bytes) &&
                  alignof(struct fb_var_screeninfo) <= 8U,
              "a saved fb_var_screeninfo fits SavedBytes");
static_assert(sizeof(struct vt_mode) <= sizeof(SavedBytes::bytes) && alignof(struct vt_mode) <= 8U,
              "a saved vt_mode fits SavedBytes");
static_assert(offsetof(struct input_event, code) == offsetof(struct input_event, type) + 2U &&
                  offsetof(struct input_event, value) == offsetof(struct input_event, type) + 4U,
              "type, code and value follow each other, as EventLayout reads them");

// "/dev/tty<number>" into path (number below 1000).
void terminal_path(const u32 number, char (&path)[24]) noexcept {
    const char prefix[] = "/dev/tty";
    usize at = 0U;
    for (; prefix[at] != '\0'; ++at) path[at] = prefix[at];
    if (number >= 100U) {
        path[at] = static_cast<char>('0' + static_cast<char>((number / 100U) % 10U));
        at += 1U;
    }
    if (number >= 10U) {
        path[at] = static_cast<char>('0' + static_cast<char>((number / 10U) % 10U));
        at += 1U;
    }
    path[at] = static_cast<char>('0' + static_cast<char>(number % 10U));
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

[[nodiscard]] bool channels(const struct fb_bitfield& field, const u32 offset, const u32 length) noexcept {
    return field.offset == offset && field.length == length && field.msb_right == 0U;
}

// The 32-bit order or RGB565 the mode describes; unsupported_format for
// any other (palette, planes, other offsets).
[[nodiscard]] int pixel_layout(const struct fb_fix_screeninfo& fixed, const struct fb_var_screeninfo& variable,
                               u32& pixel_bytes, SurfacePixelOrder& order) noexcept {
    if (fixed.type != FB_TYPE_PACKED_PIXELS || fixed.visual != FB_VISUAL_TRUECOLOR) return unsupported_format;
    if (variable.bits_per_pixel == 32U && channels(variable.green, 8U, 8U)) {
        pixel_bytes = 4U;
        if (channels(variable.red, 16U, 8U) && channels(variable.blue, 0U, 8U)) {
            order = SurfacePixelOrder::bgrx;
            return 0;
        }
        if (channels(variable.red, 0U, 8U) && channels(variable.blue, 16U, 8U)) {
            order = SurfacePixelOrder::rgbx;
            return 0;
        }
        return unsupported_format;
    }
    if (variable.bits_per_pixel == 16U && channels(variable.red, 11U, 5U) && channels(variable.green, 5U, 6U) &&
        channels(variable.blue, 0U, 5U)) {
        pixel_bytes = 2U;
        order = SurfacePixelOrder::automatic;
        return 0;
    }
    return unsupported_format;
}

[[nodiscard]] bool two_pages_fit(const struct fb_fix_screeninfo& fixed,
                                 const struct fb_var_screeninfo& variable) noexcept {
    const bool tall = variable.yres_virtual >= 2U * variable.yres;
    const usize needed = static_cast<usize>(fixed.line_length) * variable.yres * 2U;
    return tall && fixed.ypanstep != 0U && needed <= fixed.smem_len;
}

} // namespace

int map_framebuffer(const int device, const usize bytes, Byte*& screen) noexcept {
    void* const mapped = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, device, 0);
    if (mapped == MAP_FAILED) return errno;
    if (madvise(mapped, bytes, MADV_DONTDUMP) != 0 || madvise(mapped, bytes, MADV_DONTFORK) != 0) {
        const int failed = errno;
        (void)munmap(mapped, bytes);
        return failed;
    }
    screen = static_cast<Byte*>(mapped);
    return 0;
}

int describe_framebuffer(const int device, const u32 want_pages, FramebufferGeometry& geometry,
                         FramebufferSaved& saved) noexcept {
    struct fb_fix_screeninfo fixed{};
    struct fb_var_screeninfo variable{};
    if (ioctl(device, FBIOGET_FSCREENINFO, &fixed) != 0) return errno;
    if (ioctl(device, FBIOGET_VSCREENINFO, &variable) != 0) return errno;
    u32 pixel_bytes = 0U;
    SurfacePixelOrder order = SurfacePixelOrder::automatic;
    const int layout = pixel_layout(fixed, variable, pixel_bytes, order);
    if (layout != 0) return layout;
    std::memset(&saved, 0, sizeof(saved));
    std::memcpy(saved.mode.bytes, &variable, sizeof(variable));
    saved.changed = false;
    u32 pages = 1U;
    if (want_pages == 2U && fixed.ypanstep != 0U) {
        if (two_pages_fit(fixed, variable)) {
            pages = 2U;
        } else {
            // Ask for a second page below the first.
            struct fb_var_screeninfo taller = variable;
            taller.yres_virtual = 2U * variable.yres;
            taller.yoffset = 0U;
            taller.activate = FB_ACTIVATE_NOW;
            if (ioctl(device, FBIOPUT_VSCREENINFO, &taller) == 0) {
                saved.changed = true;
                struct fb_fix_screeninfo fixed_after{};
                struct fb_var_screeninfo variable_after{};
                const bool read = ioctl(device, FBIOGET_FSCREENINFO, &fixed_after) == 0 &&
                                  ioctl(device, FBIOGET_VSCREENINFO, &variable_after) == 0;
                u32 bytes_after = 0U;
                SurfacePixelOrder order_after = SurfacePixelOrder::automatic;
                const bool same = read && variable_after.xres == variable.xres &&
                                  variable_after.yres == variable.yres &&
                                  pixel_layout(fixed_after, variable_after, bytes_after, order_after) == 0 &&
                                  bytes_after == pixel_bytes && order_after == order;
                if (same && two_pages_fit(fixed_after, variable_after)) {
                    fixed = fixed_after;
                    variable = variable_after;
                    pages = 2U;
                } else {
                    // Refused in effect: the mode as it was, one page.
                    (void)ioctl(device, FBIOPUT_VSCREENINFO, saved.mode.bytes);
                    saved.changed = false;
                    if (ioctl(device, FBIOGET_FSCREENINFO, &fixed) != 0) return errno;
                    if (ioctl(device, FBIOGET_VSCREENINFO, &variable) != 0) return errno;
                }
            }
        }
    }
    const usize row_bytes = fixed.line_length;
    const FramebufferGeometry found{variable.xres,
                                    variable.yres,
                                    row_bytes,
                                    row_bytes * variable.yres * pages,
                                    pixel_bytes,
                                    order,
                                    pages};
    if (found.map_bytes > fixed.smem_len) return unsupported_format;
    geometry = found;
    return 0;
}

int show_page(const int device, const FramebufferGeometry& geometry, const u32 page) noexcept {
    struct fb_var_screeninfo variable{};
    if (ioctl(device, FBIOGET_VSCREENINFO, &variable) != 0) return errno;
    variable.xoffset = 0U;
    variable.yoffset = page * geometry.height;
    // Where the driver waits for the vertical blank, the pan lands on one;
    // a driver without the call pans at once.
    __u32 screen = 0U;
    (void)ioctl(device, FBIO_WAITFORVSYNC, &screen);
    if (ioctl(device, FBIOPAN_DISPLAY, &variable) != 0) return errno;
    return 0;
}

void restore_framebuffer(const int device, const FramebufferSaved& saved) noexcept {
    struct fb_var_screeninfo variable{};
    std::memcpy(&variable, saved.mode.bytes, sizeof(variable));
    if (saved.changed) {
        variable.activate = FB_ACTIVATE_NOW;
        (void)ioctl(device, FBIOPUT_VSCREENINFO, &variable);
        return;
    }
    (void)ioctl(device, FBIOPAN_DISPLAY, &variable);
}

int open_active_terminal(u32& number) noexcept {
    const int console = ::open("/dev/tty0", O_RDWR | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    if (console < 0) return -errno;
    struct vt_stat state{};
    if (ioctl(console, VT_GETSTATE, &state) != 0) {
        const int code = errno;
        (void)::close(console);
        return -code;
    }
    (void)::close(console);
    char path[24] = {};
    terminal_path(state.v_active, path);
    const int terminal = ::open(path, O_RDWR | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    if (terminal < 0) return -errno;
    number = state.v_active;
    return terminal;
}

int take_terminal(const int terminal, const int release_signal, const int acquire_signal,
                  TerminalSaved& saved) noexcept {
    int keyboard_mode = K_XLATE;
    if (ioctl(terminal, KDGKBMODE, &keyboard_mode) != 0) return errno;
    struct vt_mode switching{};
    if (ioctl(terminal, VT_GETMODE, &switching) != 0) return errno;
    if (ioctl(terminal, KDSKBMODE, K_OFF) != 0) return errno;
    struct vt_mode process{};
    process.mode = VT_PROCESS;
    process.waitv = 0;
    process.relsig = static_cast<short>(release_signal);
    process.acqsig = static_cast<short>(acquire_signal);
    process.frsig = 0;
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
    if (ioctl(terminal, VT_RELDISP, 1) != 0) return errno;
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
