#pragma once

// The display surface's input (surface.hpp): evdev events, as FreeBSD's
// evdev(4) and Linux's input layer report them from /dev/input/event*
// (struct input_event's type, code and value, in the Linux numbering both
// share, FreeBSD's sys/dev/evdev/input-event-codes.h), turned into
// SurfaceEvents.
//
// Pure code: no system call, no allocation, fixed state. The framebuffer
// backend (src/hosted/posix/surface_framebuffer.cpp) reads each device's
// bytes, cuts them into events with decode_events (the record layout is
// the system's, from its declaration: surface_framebuffer_os.hpp), and
// feeds each event here; set_axes gives each device's absolute-axis
// ranges (EVIOCGABS) when it opens. Tested on every host
// (tests/surface_tests.cpp): the state properties over every sequence of up
// to six events of a fixed alphabet, and recorded device bytes (a
// multitouch panel's two-finger touch, a keyboard, a dropped report) cut
// and fed whole.
//
// The rules:
// - Keys (codes below 256) are reported at once: a key event (the usage of
//   surface_keys.hpp, the evdev code as scan_code, value 1 down, 2 repeat,
//   0 up), then, for a press or repeat that types, a text event. Held
//   modifier keys make the modifier bits; Caps Lock and Num Lock toggle on
//   each press (Num Lock starts on).
// - Pointer motion, buttons and wheels collect per device until that
//   device's SYN_REPORT, then come out in this order: one move (when the
//   position changed), one down or up per button whose state changed
//   (primary, secondary, middle), one wheel (when it turned). Relative
//   motion moves the pointer by device units = pixels; absolute axes (a
//   tablet, a single-touch screen, QEMU's usb-tablet) map their range onto
//   the surface. The pointer stays within the surface; it starts at the
//   centre.
// - A multitouch device (DeviceAxes::multitouch: it reports
//   ABS_MT_POSITION_X and Y; protocol B, ABS_MT_SLOT and
//   ABS_MT_TRACKING_ID) gives touch events, not pointer events: at its
//   SYN_REPORT, for each slot in order, a down for a contact that began, a
//   move for one whose mapped point changed, an up for one that lifted
//   (tracking id -1); a slot whose tracking id changed while down lifts
//   and begins again. The legacy single-touch events such a device also
//   sends (ABS_X, ABS_Y, BTN_TOUCH) are ignored, so a touch is never also a
//   mouse press. Only the point is read: no ABS_MT_TOUCH_MAJOR, WIDTH,
//   ORIENTATION or PRESSURE (the finger size is fixed, never the contact's).
// - SYN_DROPPED discards what the device collected since its last report
//   (evdev's rule: the events between are lost); keys already reported
//   stand; every contact down on that device is cancelled (a cancel event
//   each), and its slots start again from the next tracking id.
// - BTN_LEFT, BTN_RIGHT, BTN_MIDDLE are the three buttons; BTN_TOUCH is the
//   primary button (single-touch devices). Other buttons and event types
//   are ignored.

#include "stxlib/surface.hpp"
#include "stxlib/types.hpp"

namespace stxlib::surface_input {

inline constexpr u32 devices_max = 16;
// Contacts a multitouch device is followed for (slots 0..9; ten-finger
// panels such as the WaveShare WS170120's hmt(4)); higher slots are
// ignored.
inline constexpr u32 slots_max = 10;
// The most events one fed event produces: a report of a multitouch device
// (per slot at most an up for the contact it held, then a down and an up
// for one that began and lifted within the frame) after its pointer part
// (move, three buttons, wheel).
inline constexpr usize events_per_input_max = 3U * slots_max + 5U;

// evdev's numbering (input-event-codes.h).
inline constexpr u16 ev_syn = 0x00U;
inline constexpr u16 ev_key = 0x01U;
inline constexpr u16 ev_rel = 0x02U;
inline constexpr u16 ev_abs = 0x03U;
inline constexpr u16 syn_report = 0U;
inline constexpr u16 syn_dropped = 3U;
inline constexpr u16 rel_x = 0x00U;
inline constexpr u16 rel_y = 0x01U;
inline constexpr u16 rel_hwheel = 0x06U;
inline constexpr u16 rel_wheel = 0x08U;
inline constexpr u16 abs_x = 0x00U;
inline constexpr u16 abs_y = 0x01U;
inline constexpr u16 abs_mt_slot = 0x2FU;
inline constexpr u16 abs_mt_position_x = 0x35U;
inline constexpr u16 abs_mt_position_y = 0x36U;
inline constexpr u16 abs_mt_tracking_id = 0x39U;
inline constexpr u16 btn_left = 0x110U;
inline constexpr u16 btn_right = 0x111U;
inline constexpr u16 btn_middle = 0x112U;
inline constexpr u16 btn_touch = 0x14AU;

struct RawEvent final {
    u16 type;
    u16 code;
    i32 value;
};

// Where a system's struct input_event keeps its fields: records of
// `record_bytes`, with type (u16), code (u16) and value (i32) at
// type_offset, type_offset + 2 and type_offset + 4, in the host's byte
// order. Both systems' 64-bit layout is a 16-byte struct timeval, then
// the three: 24 bytes, type at 16.
struct EventLayout final {
    usize record_bytes;
    usize type_offset;
};

// Cuts `length` bytes read from an event device into events, at most
// `capacity`, in order. Only whole records are cut (a read returns whole
// records; a partial tail is ignored). Requires record_bytes at least
// type_offset + 8. Returns how many were written.
[[nodiscard]] usize decode_events(const Byte* bytes, usize length, EventLayout layout, RawEvent* out,
                                  usize capacity) noexcept;

// A device's absolute axis: used when maximum > minimum.
struct AxisRange final {
    i32 minimum;
    i32 maximum;
};

// What a device's absolute axes are, read when it opens.
struct DeviceAxes final {
    AxisRange x;
    AxisRange y;
    AxisRange mt_x;
    AxisRange mt_y;
    // It reports ABS_MT_POSITION_X and ABS_MT_POSITION_Y.
    bool multitouch;
};

// The contact identity of a device's slot: device and slot, so two
// devices' contacts never share one.
[[nodiscard]] constexpr u32 contact_of(const u32 device, const u32 slot) noexcept { return (device << 8U) | slot; }

class Tracker final {
public:
    // A surface of width by height pixels, both at least 1.
    Tracker(u32 width, u32 height) noexcept;

    // The axes of `device` (below devices_max; others are ignored), from
    // when it opened; a device given none has no absolute axes and is not
    // multitouch. Setting them forgets what the device collected and its
    // contacts (a reopened device starts again).
    void set_axes(u32 device, const DeviceAxes& axes) noexcept;

    // Feeds one event of `device` (below devices_max; others are ignored)
    // and writes the events it completes to out (room for
    // events_per_input_max). Returns how many.
    usize feed(u32 device, const RawEvent& event, u64 time_ms, SurfaceEvent* out) noexcept;

    // Cancels every contact down on `device` (it closed or was unplugged),
    // writing a cancel event for each to out (room for slots_max). Returns
    // how many.
    usize lose_device(u32 device, u64 time_ms, SurfaceEvent* out) noexcept;

    [[nodiscard]] i32 x() const noexcept { return x_; }
    [[nodiscard]] i32 y() const noexcept { return y_; }
    [[nodiscard]] u8 modifiers() const noexcept;
    // Bit 0 primary, 1 secondary, 2 middle.
    [[nodiscard]] u8 buttons() const noexcept { return buttons_; }
    // Contacts down on `device` (0 for another device).
    [[nodiscard]] u32 contacts_down(u32 device) const noexcept;

private:
    struct Pending final {
        i64 dx;
        i64 dy;
        i32 abs_x;
        i32 abs_y;
        bool has_abs_x;
        bool has_abs_y;
        i64 wheel;
        i64 hwheel;
        // Bit b set: button b was reported in this frame, with state in
        // button_state's bit b.
        u8 button_seen;
        u8 button_state;
    };

    // One multitouch slot: what was last reported (down, at x and y in
    // surface pixels, with its tracking id) and what this frame changed.
    struct Slot final {
        // A contact was reported down, at x and y (surface pixels).
        bool down;
        i32 x;
        i32 y;
        // The device's view: the slot holds a contact (a tracking id at
        // least 0), with that id, and its last raw values (device units).
        bool active;
        i32 tracking_id;
        i32 raw_x;
        i32 raw_y;
        // What this frame changed.
        bool moved;
        bool began;
        bool lifted;
    };

    struct Contacts final {
        u32 current_slot;
        Slot slots[slots_max];
    };

    usize key(const RawEvent& event, u64 time_ms, SurfaceEvent* out) noexcept;
    usize report(u32 device, u64 time_ms, SurfaceEvent* out) noexcept;
    usize report_touches(u32 device, u64 time_ms, SurfaceEvent* out) noexcept;
    void touch_axis(u32 device, const RawEvent& event) noexcept;
    void clear(u32 device) noexcept;

    u32 width_;
    u32 height_;
    i32 x_;
    i32 y_;
    u8 buttons_;
    // Bit (usage - 0xE0) set while that modifier key is held.
    u8 held_modifiers_;
    bool caps_lock_;
    bool num_lock_;
    Pending pending_[devices_max];
    DeviceAxes axes_[devices_max];
    Contacts contacts_[devices_max];
};

// Where absolute value `value` of an axis falls on a surface side of
// `pixels` (at least 1): minimum..maximum maps linearly onto 0..pixels-1,
// rounding down; values outside the range clamp. Requires maximum > minimum.
[[nodiscard]] i32 map_absolute(i32 value, AxisRange range, u32 pixels) noexcept;

} // namespace stxlib::surface_input
