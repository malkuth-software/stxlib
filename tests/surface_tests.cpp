// Tests of the display surface's pure parts (surface.hpp; core/surface_keys,
// core/surface_input, core/surface_blit) on every host, and of
// open_surface where the family has no surface. Bounds, each exhaustive:
// - keys: all 65536 evdev codes; all 256 usages for the modifier bits;
//   all 256 usages x 16 modifier sets x Caps Lock x Num Lock for the text;
// - the tracker: every sequence of 1 to 6 events over a 12-event alphabet
//   (12^6 = 2,985,984 sequences of six, and all shorter ones as prefixes)
//   on a 5 by 3 surface, against a model of position, buttons and
//   modifiers;
// - map_absolute: every range with minimum in -3..3 and span 1..6, every
//   value from minimum - 2 to maximum + 2, every side of 1..7 pixels,
//   against floor((v - min) * (p - 1) / span) with clamping; and the
//   extreme range INT_MIN..INT_MAX at sides 1, 2 and 16384;
// - multitouch (protocol B): every sequence of 1 to 6 events over a
//   10-event alphabet (two slots, two tracking ids and the lift, positions,
//   BTN_TOUCH, the report and SYN_DROPPED; 10^6 sequences) on a direct
//   device, against the rules every sequence must keep: events only at a
//   report or a drop, only touch events, at most events_per_input_max; per
//   contact down and up (or cancel) alternate, starting with down; a
//   tracking id that begins in a frame gives that frame a down, even when
//   it lifts in the same frame (a tap is not lost); a drop cancels every
//   contact down; contacts_down matches; points stay on the surface;
// - decode_events over recorded evdev bytes (a WaveShare hmt(4) two-finger
//   touch, a key with its text, a drop), in the 24-byte records of a
//   64-bit system and the 16-byte records of one with 32-bit time: every
//   length of the recording (a cut record is not decoded) and every
//   capacity, then the decoded stream through the tracker;
// - blit: rect_within over every x, y in 0..6 and width, height in 0..6 on
//   a 5 by 4 surface, plus the values whose sums overflow 32 bits; every
//   rectangle within it copied in all three formats, every pixel inside
//   checked converted and every pixel outside untouched; rgb565_of over
//   all 2^24 colours;
// - damaged rows: plan_rows over every set of one or two rectangles on a 6
//   by 5 surface (315 rectangles, 99,225 pairs) and 20,000 seeded sets of
//   three or four with room for 1 to 4 bands, against its rules (sorted
//   and apart, every damaged pixel covered, no undamaged row unless out of
//   room), with copy_bands in all three formats changing exactly the band
//   pixels; and two pages flipped over every pair of frames' rectangles,
//   each frame's plan carrying the last one's bands, the page shown equal
//   to the frame every time.
// The backend's system calls (posix/surface_framebuffer.cpp and its
// FreeBSD and Linux files) are checked on the devices: the board's drawing
// test target and the framebuffer example, not here.

#include "core/surface_blit.hpp"
#include "core/surface_input.hpp"
#include "core/surface_keys.hpp"
#include "stxlib/capabilities.hpp"
#include "stxlib/surface.hpp"
#include "test_support.hpp"

#include <climits>
#include <cstring>

namespace {

using stxlib::Byte;
using stxlib::i32;
using stxlib::i64;
using stxlib::u8;
using stxlib::u16;
using stxlib::u32;
using stxlib::u64;
using stxlib::usize;

namespace keys = stxlib::surface_keys;
namespace input = stxlib::surface_input;
namespace blit = stxlib::surface_blit;

// ---- keys -------------------------------------------------------------------

void keys_table() {
    bool seen[256] = {};
    u32 mapped = 0;
    bool injective = true;
    bool in_page = true;
    for (u32 code = 0; code < 65536U; ++code) {
        const u32 usage = keys::usage_of_code(code);
        if (code >= keys::evdev_code_count) {
            CHECK(usage == 0U);
            if (usage != 0U) break;
            continue;
        }
        if (usage == 0U) continue;
        mapped += 1U;
        if (usage > 0xE7U) in_page = false;
        if (usage < 256U) {
            if (seen[usage]) injective = false;
            seen[usage] = true;
        }
    }
    CHECK(mapped == 132U);
    CHECK(injective);
    CHECK(in_page);
    // The letters from the keyboard's rows (evdev numbers the keys by
    // position: Q..P 16..25, A..L 30..38, Z..M 44..50); usage = 4 + letter.
    const char* const rows[3] = {"qwertyuiop", "asdfghjkl", "zxcvbnm"};
    const u32 starts[3] = {16U, 30U, 44U};
    for (u32 row = 0; row < 3U; ++row) {
        for (u32 column = 0; rows[row][column] != '\0'; ++column) {
            const u32 letter = static_cast<u32>(rows[row][column] - 'a');
            CHECK(keys::usage_of_code(starts[row] + column) == 0x04U + letter);
        }
    }
    // The digit row 2..11 is "1234567890", usages 0x1E..0x27 in that order.
    for (u32 index = 0; index < 10U; ++index) CHECK(keys::usage_of_code(2U + index) == 0x1EU + index);
    // F1..F10 59..68, F11 87, F12 88, F13..F24 183..194.
    for (u32 index = 0; index < 10U; ++index) CHECK(keys::usage_of_code(59U + index) == 0x3AU + index);
    CHECK(keys::usage_of_code(87U) == 0x44U);
    CHECK(keys::usage_of_code(88U) == 0x45U);
    for (u32 index = 0; index < 12U; ++index) CHECK(keys::usage_of_code(183U + index) == 0x68U + index);
    // The modifiers: LEFTCTRL 29, LEFTSHIFT 42, LEFTALT 56, LEFTMETA 125,
    // RIGHTCTRL 97, RIGHTSHIFT 54, RIGHTALT 100, RIGHTMETA 126.
    CHECK(keys::usage_of_code(29U) == 0xE0U);
    CHECK(keys::usage_of_code(42U) == 0xE1U);
    CHECK(keys::usage_of_code(56U) == 0xE2U);
    CHECK(keys::usage_of_code(125U) == 0xE3U);
    CHECK(keys::usage_of_code(97U) == 0xE4U);
    CHECK(keys::usage_of_code(54U) == 0xE5U);
    CHECK(keys::usage_of_code(100U) == 0xE6U);
    CHECK(keys::usage_of_code(126U) == 0xE7U);
    CHECK(keys::usage_of_code(1U) == 0x29U);  // ESC
    CHECK(keys::usage_of_code(28U) == 0x28U); // ENTER
    CHECK(keys::usage_of_code(57U) == 0x2CU); // SPACE
}

void keys_modifiers() {
    for (u32 usage = 0; usage < 256U; ++usage) {
        u8 expected = 0U;
        if (usage == 0xE0U || usage == 0xE4U) expected = keys::modifier_control;
        if (usage == 0xE1U || usage == 0xE5U) expected = keys::modifier_shift;
        if (usage == 0xE2U || usage == 0xE6U) expected = keys::modifier_alt;
        if (usage == 0xE3U || usage == 0xE7U) expected = keys::modifier_meta;
        CHECK(keys::modifier_of_usage(usage) == expected);
    }
}

// The US layout written out by key, independently of the implementation's
// tables: for each usage, the unshifted and shifted characters.
char reference_text(const u32 usage, const u8 modifiers, const bool caps, const bool num) {
    if ((modifiers & 0x0EU) != 0U) return 0;
    const bool shift = (modifiers & 1U) != 0U;
    if (usage >= 0x04U && usage <= 0x1DU) {
        const char* const lower = "abcdefghijklmnopqrstuvwxyz";
        const char* const upper = "ABCDEFGHIJKLMNOPQRSTUVWXYZ";
        return (shift != caps) ? upper[usage - 0x04U] : lower[usage - 0x04U];
    }
    struct Pair final {
        u32 usage;
        char plain;
        char shifted;
    };
    const Pair pairs[] = {
        {0x1EU, '1', '!'}, {0x1FU, '2', '@'}, {0x20U, '3', '#'}, {0x21U, '4', '$'}, {0x22U, '5', '%'},
        {0x23U, '6', '^'}, {0x24U, '7', '&'}, {0x25U, '8', '*'}, {0x26U, '9', '('}, {0x27U, '0', ')'},
        {0x2CU, ' ', ' '}, {0x2DU, '-', '_'}, {0x2EU, '=', '+'}, {0x2FU, '[', '{'}, {0x30U, ']', '}'},
        {0x31U, '\\', '|'}, {0x33U, ';', ':'}, {0x34U, '\'', '"'}, {0x35U, '`', '~'}, {0x36U, ',', '<'},
        {0x37U, '.', '>'}, {0x38U, '/', '?'}, {0x64U, '\\', '|'}, {0x54U, '/', '/'}, {0x55U, '*', '*'},
        {0x56U, '-', '-'}, {0x57U, '+', '+'}, {0x67U, '=', '='},
    };
    for (const Pair& pair : pairs) {
        if (pair.usage == usage) return shift ? pair.shifted : pair.plain;
    }
    if (num) {
        const char* const keypad = "1234567890.";
        if (usage >= 0x59U && usage <= 0x63U) return keypad[usage - 0x59U];
    }
    return 0;
}

void keys_text() {
    u32 mismatches = 0;
    for (u32 usage = 0; usage < 256U; ++usage) {
        for (u32 modifiers = 0; modifiers < 16U; ++modifiers) {
            for (u32 locks = 0; locks < 4U; ++locks) {
                const bool caps = (locks & 1U) != 0U;
                const bool num = (locks & 2U) != 0U;
                const char got = keys::text_of_usage(usage, static_cast<u8>(modifiers), caps, num);
                if (got != reference_text(usage, static_cast<u8>(modifiers), caps, num)) mismatches += 1U;
            }
        }
    }
    CHECK(mismatches == 0U);
}

// ---- tracker ----------------------------------------------------------------

constexpr u32 surface_width = 5U;
constexpr u32 surface_height = 3U;
constexpr input::AxisRange x_range{0, 100};
constexpr input::AxisRange y_range{0, 0}; // no absolute Y: relative only
constexpr input::DeviceAxes pointer_axes{x_range, y_range, {0, 0}, {0, 0}, false};

const input::RawEvent alphabet[12] = {
    {input::ev_rel, input::rel_x, 1},      {input::ev_rel, input::rel_x, -7},
    {input::ev_rel, input::rel_y, 2},      {input::ev_abs, input::abs_x, 100},
    {input::ev_key, input::btn_left, 1},   {input::ev_key, input::btn_left, 0},
    {input::ev_key, input::btn_right, 1},  {input::ev_rel, input::rel_wheel, 1},
    {input::ev_syn, input::syn_report, 0}, {input::ev_syn, input::syn_dropped, 0},
    {input::ev_key, 42U, 1},               {input::ev_key, 30U, 1},
};

struct Model final {
    i64 x;
    i64 y;
    i64 dx;
    i64 dy;
    bool has_abs;
    i32 abs_x;
    i64 wheel;
    u8 buttons;
    u8 seen;
    u8 state;
    bool shift;
};

i64 clamp_model(const i64 value, const u32 pixels) {
    if (value < 0) return 0;
    if (value > static_cast<i64>(pixels) - 1) return static_cast<i64>(pixels) - 1;
    return value;
}

// Feeds one alphabet event to both; returns false on any disagreement.
bool step(input::Tracker& tracker, Model& model, const u32 letter) {
    stxlib::SurfaceEvent out[input::events_per_input_max] = {};
    const input::RawEvent& event = alphabet[letter];
    const usize made = tracker.feed(0U, event, 7U, out);
    if (made > input::events_per_input_max) return false;
    if (event.type == input::ev_rel && event.code == input::rel_x) model.dx += event.value;
    if (event.type == input::ev_rel && event.code == input::rel_y) model.dy += event.value;
    if (event.type == input::ev_rel && event.code == input::rel_wheel) model.wheel += event.value;
    if (event.type == input::ev_abs) {
        model.has_abs = true;
        model.abs_x = event.value;
    }
    if (event.type == input::ev_key && event.code >= 256U) {
        const u8 bit = event.code == input::btn_left ? 1U : 2U;
        model.seen = static_cast<u8>(model.seen | bit);
        model.state = event.value == 1 ? static_cast<u8>(model.state | bit) : static_cast<u8>(model.state & ~bit);
    }
    if (event.type == input::ev_syn && event.code == input::syn_dropped) {
        model.dx = 0;
        model.dy = 0;
        model.has_abs = false;
        model.wheel = 0;
        model.seen = 0U;
        model.state = 0U;
        return made == 0U;
    }
    if (event.type == input::ev_key && event.code < 256U) {
        if (event.code == 42U) model.shift = true;
        const u8 modifiers = model.shift ? 1U : 0U;
        if (made < 1U || out[0].kind != stxlib::SurfaceEventKind::key || out[0].modifiers != modifiers) return false;
        if (event.code == 30U) {
            if (made != 2U || out[1].kind != stxlib::SurfaceEventKind::text) return false;
            return out[1].text[0] == static_cast<Byte>(model.shift ? 'A' : 'a');
        }
        return made == 1U;
    }
    if (!(event.type == input::ev_syn && event.code == input::syn_report)) return made == 0U;
    // The report: the model's expected events, in order.
    i64 new_x = clamp_model(model.x + model.dx, surface_width);
    const i64 new_y = clamp_model(model.y + model.dy, surface_height);
    if (model.has_abs) new_x = input::map_absolute(model.abs_x, x_range, surface_width);
    usize at = 0U;
    if (new_x != model.x || new_y != model.y) {
        if (at >= made || out[at].kind != stxlib::SurfaceEventKind::pointer ||
            out[at].action != stxlib::SurfacePointerAction::move || out[at].x != new_x || out[at].y != new_y) {
            return false;
        }
        at += 1U;
    }
    model.x = new_x;
    model.y = new_y;
    for (u32 index = 0; index < 2U; ++index) {
        const u8 bit = static_cast<u8>(1U << index);
        if ((model.seen & bit) == 0U) continue;
        const bool pressed = (model.state & bit) != 0U;
        if (pressed == ((model.buttons & bit) != 0U)) continue;
        model.buttons = pressed ? static_cast<u8>(model.buttons | bit) : static_cast<u8>(model.buttons & ~bit);
        const stxlib::SurfaceButton button = index == 0U ? stxlib::SurfaceButton::primary : stxlib::SurfaceButton::secondary;
        if (at >= made || out[at].button != button ||
            out[at].action != (pressed ? stxlib::SurfacePointerAction::down : stxlib::SurfacePointerAction::up) ||
            out[at].x != model.x || out[at].y != model.y) {
            return false;
        }
        at += 1U;
    }
    if (model.wheel != 0) {
        if (at >= made || out[at].kind != stxlib::SurfaceEventKind::wheel || out[at].wheel_y != model.wheel) return false;
        at += 1U;
    }
    model.dx = 0;
    model.dy = 0;
    model.has_abs = false;
    model.wheel = 0;
    model.seen = 0U;
    model.state = 0U;
    return at == made && tracker.x() == model.x && tracker.y() == model.y && tracker.buttons() == model.buttons;
}

void tracker_sequences() {
    constexpr u32 letters = 12U;
    constexpr u32 length = 6U;
    u32 total = 1U;
    for (u32 index = 0; index < length; ++index) total *= letters;
    u32 failures = 0;
    for (u32 sequence = 0; sequence < total; ++sequence) {
        input::Tracker tracker(surface_width, surface_height);
        tracker.set_axes(0U, pointer_axes);
        Model model{static_cast<i64>(surface_width / 2U), static_cast<i64>(surface_height / 2U), 0, 0, false, 0, 0,
                    0U, 0U, 0U, false};
        u32 rest = sequence;
        for (u32 position = 0; position < length; ++position) {
            const u32 letter = rest % letters;
            rest /= letters;
            if (!step(tracker, model, letter)) {
                failures += 1U;
                break;
            }
            if (tracker.x() < 0 || tracker.x() >= static_cast<i32>(surface_width) || tracker.y() < 0 ||
                tracker.y() >= static_cast<i32>(surface_height)) {
                failures += 1U;
                break;
            }
        }
    }
    CHECK(failures == 0U);
}

void tracker_other_devices() {
    input::Tracker tracker(4U, 4U);
    stxlib::SurfaceEvent out[input::events_per_input_max] = {};
    const input::RawEvent motion{input::ev_rel, input::rel_x, 1};
    const input::RawEvent report{input::ev_syn, input::syn_report, 0};
    tracker.set_axes(0U, pointer_axes);
    tracker.set_axes(1U, pointer_axes);
    tracker.set_axes(input::devices_max, pointer_axes); // ignored: past the devices followed
    CHECK(tracker.feed(input::devices_max, motion, 0U, out) == 0U);
    CHECK(tracker.feed(1U, motion, 0U, out) == 0U);
    // Device 1's motion is not device 0's report.
    CHECK(tracker.feed(0U, report, 0U, out) == 0U);
    CHECK(tracker.feed(1U, report, 0U, out) == 1U);
    CHECK(tracker.lose_device(input::devices_max, 0U, out) == 0U);
    CHECK(out[0].x == 3 && out[0].y == 2);
}

// ---- multitouch -------------------------------------------------------------

constexpr u32 touch_width = 7U;
constexpr u32 touch_height = 5U;
constexpr input::AxisRange touch_x{0, 60};
constexpr input::AxisRange touch_y{0, 40};
constexpr input::DeviceAxes touch_axes{touch_x, touch_y, touch_x, touch_y, true};

const input::RawEvent touch_alphabet[10] = {
    {input::ev_abs, input::abs_mt_slot, 0},        {input::ev_abs, input::abs_mt_slot, 1},
    {input::ev_abs, input::abs_mt_tracking_id, 7}, {input::ev_abs, input::abs_mt_tracking_id, 8},
    {input::ev_abs, input::abs_mt_tracking_id, -1}, {input::ev_abs, input::abs_mt_position_x, 60},
    {input::ev_abs, input::abs_mt_position_y, 13},  {input::ev_key, input::btn_touch, 1},
    {input::ev_syn, input::syn_report, 0},          {input::ev_syn, input::syn_dropped, 0},
};

// What the rules need of each slot: the tracking id it holds (-1 none),
// whether one began in this frame, and whether its contact is down as
// reported so far.
struct TouchModel final {
    u32 slot;
    i32 tracking[2];
    bool began[2];
    bool down[2];
};

// Feeds one alphabet event to the tracker and checks the rules; returns
// false on a breach.
bool touch_step(input::Tracker& tracker, TouchModel& model, const u32 letter) {
    stxlib::SurfaceEvent out[input::events_per_input_max] = {};
    const input::RawEvent& event = touch_alphabet[letter];
    const usize made = tracker.feed(0U, event, 3U, out);
    if (made > input::events_per_input_max) return false;
    const bool report = event.type == input::ev_syn && event.code == input::syn_report;
    const bool dropped = event.type == input::ev_syn && event.code == input::syn_dropped;
    if (!report && !dropped) {
        if (made != 0U) return false;
        if (event.code == input::abs_mt_slot) model.slot = static_cast<u32>(event.value);
        if (event.code == input::abs_mt_tracking_id) {
            const u32 slot = model.slot;
            if (event.value >= 0 && model.tracking[slot] != event.value) model.began[slot] = true;
            model.tracking[slot] = event.value;
        }
        return true;
    }
    bool saw_down[2] = {false, false};
    for (usize index = 0U; index < made; ++index) {
        const stxlib::SurfaceEvent& touch = out[index];
        if (touch.kind != stxlib::SurfaceEventKind::touch || touch.contact > 1U) return false;
        if (touch.x < 0 || touch.x >= static_cast<i32>(touch_width) || touch.y < 0 ||
            touch.y >= static_cast<i32>(touch_height)) {
            return false;
        }
        const u32 contact = touch.contact;
        switch (touch.action) {
        case stxlib::SurfacePointerAction::down:
            if (dropped || model.down[contact]) return false;
            model.down[contact] = true;
            saw_down[contact] = true;
            break;
        case stxlib::SurfacePointerAction::up:
            if (dropped || !model.down[contact]) return false;
            model.down[contact] = false;
            break;
        case stxlib::SurfacePointerAction::move:
            if (dropped || !model.down[contact]) return false;
            break;
        case stxlib::SurfacePointerAction::cancel:
            if (!dropped || !model.down[contact]) return false;
            model.down[contact] = false;
            break;
        default:
            return false;
        }
    }
    if (dropped) {
        if (model.down[0] || model.down[1]) return false;
        const TouchModel cleared{0U, {-1, -1}, {false, false}, {false, false}};
        model = cleared;
        return tracker.contacts_down(0U) == 0U;
    }
    for (u32 slot = 0U; slot < 2U; ++slot) {
        if (model.began[slot] && !saw_down[slot]) return false;
        // A contact whose id lifted is not down after the report.
        if (model.tracking[slot] < 0 && model.down[slot]) return false;
        model.began[slot] = false;
    }
    const u32 down = (model.down[0] ? 1U : 0U) + (model.down[1] ? 1U : 0U);
    return tracker.contacts_down(0U) == down;
}

void touch_sequences() {
    constexpr u32 letters = 10U;
    constexpr u32 length = 6U;
    u32 total = 1U;
    for (u32 index = 0; index < length; ++index) total *= letters;
    u32 failures = 0;
    for (u32 sequence = 0; sequence < total; ++sequence) {
        input::Tracker tracker(touch_width, touch_height);
        tracker.set_axes(0U, touch_axes);
        TouchModel model{0U, {-1, -1}, {false, false}, {false, false}};
        u32 rest = sequence;
        for (u32 position = 0; position < length; ++position) {
            const u32 letter = rest % letters;
            rest /= letters;
            if (!touch_step(tracker, model, letter)) {
                failures += 1U;
                break;
            }
        }
        // The pointer never moves for a touch screen's events.
        if (tracker.x() != static_cast<i32>(touch_width / 2U) || tracker.y() != static_cast<i32>(touch_height / 2U)) {
            failures += 1U;
        }
    }
    CHECK(failures == 0U);
}

// A device that goes away mid-touch: each contact down is cancelled once,
// on that device only, and the slots start empty after.
void touch_lost_device() {
    input::Tracker tracker(touch_width, touch_height);
    tracker.set_axes(2U, touch_axes);
    tracker.set_axes(3U, touch_axes);
    stxlib::SurfaceEvent out[input::events_per_input_max] = {};
    const input::RawEvent begin[4] = {{input::ev_abs, input::abs_mt_slot, 4},
                                      {input::ev_abs, input::abs_mt_tracking_id, 30},
                                      {input::ev_abs, input::abs_mt_position_x, 30},
                                      {input::ev_syn, input::syn_report, 0}};
    for (u32 device = 2U; device <= 3U; ++device) {
        for (u32 index = 0U; index < 4U; ++index) {
            const usize made = tracker.feed(device, begin[index], 5U, out);
            if (index == 3U) {
                CHECK(made == 1U);
                CHECK(out[0].action == stxlib::SurfacePointerAction::down);
                CHECK(out[0].contact == input::contact_of(device, 4U));
                CHECK(out[0].x == 3);
            }
        }
    }
    CHECK(tracker.lose_device(2U, 9U, out) == 1U);
    CHECK(out[0].action == stxlib::SurfacePointerAction::cancel && out[0].contact == input::contact_of(2U, 4U));
    CHECK(out[0].time_ms == 9U);
    CHECK(tracker.lose_device(2U, 9U, out) == 0U);
    CHECK(tracker.contacts_down(2U) == 0U);
    CHECK(tracker.contacts_down(3U) == 1U);
    // The lost device starts over: its slot choice went with it, so a new
    // contact without a slot event is slot 0's.
    usize made = 0U;
    for (u32 index = 1U; index < 4U; ++index) made = tracker.feed(2U, begin[index], 10U, out);
    CHECK(made == 1U);
    CHECK(out[0].action == stxlib::SurfacePointerAction::down && out[0].contact == input::contact_of(2U, 0U));
    CHECK(tracker.contacts_down(2U) == 1U);
}

// ---- recorded evdev bytes ---------------------------------------------------

// One evdev record: time (two words of `time_bytes` each, zero here), then
// type, code and value, little-endian.
usize put_record(Byte* const bytes, const usize time_bytes, const u16 type, const u16 code, const i32 value) {
    usize at = 0U;
    for (; at < 2U * time_bytes; ++at) bytes[at] = static_cast<Byte>(0x40U + at);
    bytes[at] = static_cast<Byte>(type & 0xFFU);
    bytes[at + 1U] = static_cast<Byte>(type >> 8U);
    bytes[at + 2U] = static_cast<Byte>(code & 0xFFU);
    bytes[at + 3U] = static_cast<Byte>(code >> 8U);
    const u32 word = static_cast<u32>(value);
    for (u32 shift = 0U; shift < 4U; ++shift) bytes[at + 4U + shift] = static_cast<Byte>((word >> (8U * shift)) & 0xFFU);
    return 2U * time_bytes + 8U;
}

// The recording: the WaveShare panel (hmt(4), 1280 by 800, ten contacts)
// putting two fingers down, moving one, lifting both, with its legacy
// single-touch copies (BTN_TOUCH, ABS_X, ABS_Y); then the keyboard's A
// down and up; then a drop.
const input::RawEvent recording[] = {
    {input::ev_abs, input::abs_mt_slot, 0},
    {input::ev_abs, input::abs_mt_tracking_id, 41},
    {input::ev_abs, input::abs_mt_position_x, 640},
    {input::ev_abs, input::abs_mt_position_y, 400},
    {input::ev_abs, input::abs_mt_slot, 1},
    {input::ev_abs, input::abs_mt_tracking_id, 42},
    {input::ev_abs, input::abs_mt_position_x, 1280},
    {input::ev_abs, input::abs_mt_position_y, 0},
    {input::ev_key, input::btn_touch, 1},
    {input::ev_abs, input::abs_x, 640},
    {input::ev_abs, input::abs_y, 400},
    {input::ev_syn, input::syn_report, 0},
    {input::ev_abs, input::abs_mt_slot, 0},
    {input::ev_abs, input::abs_mt_position_x, 0},
    {input::ev_abs, input::abs_x, 0},
    {input::ev_syn, input::syn_report, 0},
    {input::ev_abs, input::abs_mt_tracking_id, -1},
    {input::ev_abs, input::abs_mt_slot, 1},
    {input::ev_abs, input::abs_mt_tracking_id, -1},
    {input::ev_key, input::btn_touch, 0},
    {input::ev_syn, input::syn_report, 0},
    {input::ev_key, 30U, 1},
    {input::ev_syn, input::syn_report, 0},
    {input::ev_key, 30U, 0},
    {input::ev_syn, input::syn_report, 0},
    {input::ev_syn, input::syn_dropped, 0},
};
constexpr usize recording_count = sizeof(recording) / sizeof(recording[0]);

void decode_recorded() {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    const usize time_sizes[2] = {8U, 4U};
    for (usize layout_index = 0U; layout_index < 2U; ++layout_index) {
        const usize time_bytes = time_sizes[layout_index];
        const input::EventLayout layout{2U * time_bytes + 8U, 2U * time_bytes};
        Byte bytes[recording_count * 24U] = {};
        usize length = 0U;
        for (usize index = 0U; index < recording_count; ++index) {
            const input::RawEvent& event = recording[index];
            length += put_record(bytes + length, time_bytes, event.type, event.code, event.value);
        }
        // Every length: whole records only; every capacity: as many as fit.
        u32 failures = 0U;
        for (usize cut = 0U; cut <= length; ++cut) {
            for (usize capacity = 0U; capacity <= recording_count; ++capacity) {
                input::RawEvent decoded[recording_count] = {};
                const usize count = input::decode_events(bytes, cut, layout, decoded, capacity);
                const usize whole = cut / layout.record_bytes;
                if (count != (whole < capacity ? whole : capacity)) failures += 1U;
                for (usize index = 0U; index < count; ++index) {
                    const input::RawEvent& want = recording[index];
                    if (decoded[index].type != want.type || decoded[index].code != want.code ||
                        decoded[index].value != want.value) {
                        failures += 1U;
                    }
                }
            }
        }
        CHECK(failures == 0U);
        CHECK(input::decode_events(nullptr, 0U, layout, nullptr, 0U) == 0U);
        // The decoded stream through the tracker: two contacts, a move, two
        // lifts, no pointer event from the legacy copies; then the key.
        input::RawEvent decoded[recording_count] = {};
        CHECK(input::decode_events(bytes, length, layout, decoded, recording_count) == recording_count);
        input::Tracker tracker(1280U, 800U);
        const input::DeviceAxes panel{{0, 1280}, {0, 800}, {0, 1280}, {0, 800}, true};
        tracker.set_axes(5U, panel);
        stxlib::SurfaceEvent produced[64] = {};
        usize total = 0U;
        for (usize index = 0U; index < recording_count; ++index) {
            stxlib::SurfaceEvent out[input::events_per_input_max] = {};
            const usize made = tracker.feed(5U, decoded[index], 20U + index, out);
            for (usize item = 0U; item < made && total < 64U; ++item) {
                produced[total] = out[item];
                total += 1U;
            }
        }
        CHECK(total == 8U);
        if (total == 8U) {
            const stxlib::SurfaceEvent& first = produced[0];
            CHECK(first.kind == stxlib::SurfaceEventKind::touch && first.action == stxlib::SurfacePointerAction::down);
            CHECK(first.contact == input::contact_of(5U, 0U) && first.x == 639 && first.y == 399);
            CHECK(produced[1].action == stxlib::SurfacePointerAction::down);
            CHECK(produced[1].contact == input::contact_of(5U, 1U) && produced[1].x == 1279 && produced[1].y == 0);
            CHECK(produced[2].action == stxlib::SurfacePointerAction::move && produced[2].x == 0 &&
                  produced[2].y == 399);
            CHECK(produced[3].action == stxlib::SurfacePointerAction::up && produced[3].contact == first.contact);
            CHECK(produced[4].action == stxlib::SurfacePointerAction::up &&
                  produced[4].contact == input::contact_of(5U, 1U));
            CHECK(produced[5].kind == stxlib::SurfaceEventKind::key && produced[5].down == 1U);
            CHECK(produced[6].kind == stxlib::SurfaceEventKind::text && produced[6].text[0] == static_cast<Byte>('a'));
            CHECK(produced[7].kind == stxlib::SurfaceEventKind::key && produced[7].down == 0U);
        }
        CHECK(tracker.contacts_down(5U) == 0U);
        CHECK(tracker.x() == 640 && tracker.y() == 400);
    }
#endif
}

void absolute_mapping() {
    u32 failures = 0;
    for (i32 minimum = -3; minimum <= 3; ++minimum) {
        for (i32 span = 1; span <= 6; ++span) {
            const input::AxisRange range{minimum, minimum + span};
            for (u32 pixels = 1U; pixels <= 7U; ++pixels) {
                i32 last = 0;
                for (i32 value = minimum - 2; value <= minimum + span + 2; ++value) {
                    i64 offset = static_cast<i64>(value) - minimum;
                    if (offset < 0) offset = 0;
                    if (offset > span) offset = span;
                    const i64 expected = offset * (static_cast<i64>(pixels) - 1) / span;
                    const i32 got = input::map_absolute(value, range, pixels);
                    if (got != expected || got < last) failures += 1U;
                    last = got;
                }
            }
        }
    }
    CHECK(failures == 0U);
    const input::AxisRange widest{INT_MIN, INT_MAX};
    CHECK(input::map_absolute(INT_MIN, widest, 16384U) == 0);
    CHECK(input::map_absolute(INT_MAX, widest, 16384U) == 16383);
    CHECK(input::map_absolute(0, widest, 16384U) == 8191);
    CHECK(input::map_absolute(INT_MAX, widest, 1U) == 0);
    CHECK(input::map_absolute(INT_MAX - 1, widest, 2U) == 0);
    CHECK(input::map_absolute(INT_MAX, widest, 2U) == 1);
}

// ---- blit -------------------------------------------------------------------

void blit_within() {
    u32 failures = 0;
    for (u32 x = 0; x <= 6U; ++x) {
        for (u32 y = 0; y <= 6U; ++y) {
            for (u32 width = 0; width <= 6U; ++width) {
                for (u32 height = 0; height <= 6U; ++height) {
                    const stxlib::SurfaceRect rect{x, y, width, height};
                    const bool expected = width > 0U && height > 0U && x + width <= 5U && y + height <= 4U;
                    if (blit::rect_within(rect, 5U, 4U) != expected) failures += 1U;
                }
            }
        }
    }
    CHECK(failures == 0U);
    const stxlib::SurfaceRect overflow_width{4U, 0U, 0xFFFFFFFFU, 1U};
    const stxlib::SurfaceRect overflow_height{0U, 3U, 1U, 0xFFFFFFFEU};
    CHECK(!blit::rect_within(overflow_width, 5U, 4U));
    CHECK(!blit::rect_within(overflow_height, 5U, 4U));
}

blit::FramebufferFormat format_at(const u32 format) {
    if (format == 1U) return blit::FramebufferFormat::rgb565;
    if (format == 2U) return blit::FramebufferFormat::rgbx8888;
    return blit::FramebufferFormat::bgrx8888;
}

// Byte `at` of one 32-bit target pixel made from a BGRA8 source pixel
// (format 0 BGRX: as it is; format 2 RGBX: red and blue swapped).
Byte expected_byte(const Byte* const pixel, const u32 format, const usize at) {
    if (format == 2U && at == 0U) return pixel[2];
    if (format == 2U && at == 2U) return pixel[0];
    return pixel[at];
}

void blit_copies() {
    constexpr u32 width = 5U;
    constexpr u32 height = 4U;
    Byte source[width * height * 4U];
    for (u32 index = 0; index < width * height * 4U; ++index) source[index] = static_cast<Byte>(index * 37U + 11U);
    const stxlib::SurfacePixels from{source, width * 4U, width, height};
    u32 failures = 0;
    for (u32 format = 0; format < 3U; ++format) {
        const usize pixel_bytes = format == 1U ? 2U : 4U;
        const usize row_bytes = width * pixel_bytes + 3U; // a stride wider than the row
        for (u32 x = 0; x < width; ++x) {
            for (u32 y = 0; y < height; ++y) {
                for (u32 w = 1; x + w <= width; ++w) {
                    for (u32 h = 1; y + h <= height; ++h) {
                        Byte target[(width * 4U + 3U) * height];
                        std::memset(target, 0xA5, sizeof(target));
                        const blit::FramebufferView to{target, row_bytes, width, height, format_at(format)};
                        const stxlib::SurfaceRect rect{x, y, w, h};
                        blit::copy_rect(from, to, rect);
                        for (usize offset = 0; offset < row_bytes * height; ++offset) {
                            const usize row = offset / row_bytes;
                            const usize column_byte = offset % row_bytes;
                            const usize column = column_byte / pixel_bytes;
                            const bool inside = column_byte < width * pixel_bytes && row >= y && row < y + h &&
                                                column >= x && column < x + w;
                            Byte expected = 0xA5;
                            if (inside) {
                                const Byte* const pixel = source + row * width * 4U + column * 4U;
                                if (format != 1U) {
                                    expected = expected_byte(pixel, format, column_byte % 4U);
                                } else {
                                    const u32 value = (static_cast<u32>(pixel[2] & 0xF8U) << 8U) |
                                                      (static_cast<u32>(pixel[1] & 0xFCU) << 3U) |
                                                      (static_cast<u32>(pixel[0]) >> 3U);
                                    expected = static_cast<Byte>(column_byte % 2U == 0U ? value & 0xFFU : value >> 8U);
                                }
                            }
                            if (target[offset] != expected) failures += 1U;
                        }
                    }
                }
            }
        }
    }
    CHECK(failures == 0U);
}

void blit_rgb565_all() {
    u32 failures = 0;
    for (u32 colour = 0; colour < (1U << 24U); ++colour) {
        const Byte blue = static_cast<Byte>(colour & 0xFFU);
        const Byte green = static_cast<Byte>((colour >> 8U) & 0xFFU);
        const Byte red = static_cast<Byte>(colour >> 16U);
        const u32 expected = (static_cast<u32>(red & 0xF8U) << 8U) | (static_cast<u32>(green & 0xFCU) << 3U) |
                             (static_cast<u32>(blue) >> 3U);
        if (blit::rgb565_of(blue, green, red) != static_cast<u16>(expected)) failures += 1U;
    }
    CHECK(failures == 0U);
}

// ---- damaged rows -----------------------------------------------------------

constexpr u32 plan_width = 6U;
constexpr u32 plan_height = 5U;

// Every rectangle within the plan surface.
usize plan_rects(stxlib::SurfaceRect* const rects) {
    usize count = 0U;
    for (u32 x = 0U; x < plan_width; ++x) {
        for (u32 width = 1U; x + width <= plan_width; ++width) {
            for (u32 y = 0U; y < plan_height; ++y) {
                for (u32 height = 1U; y + height <= plan_height; ++height) {
                    const stxlib::SurfaceRect rect{x, y, width, height};
                    rects[count] = rect;
                    count += 1U;
                }
            }
        }
    }
    return count;
}

// Which pixels the inputs damage, by row and column.
struct Damage final {
    bool cells[plan_height][plan_width];
};

void damage_of(const stxlib::SurfaceRect* const rects, const usize count, Damage& damage) {
    for (u32 row = 0U; row < plan_height; ++row) {
        for (u32 column = 0U; column < plan_width; ++column) damage.cells[row][column] = false;
    }
    for (usize index = 0U; index < count; ++index) {
        const stxlib::SurfaceRect& rect = rects[index];
        for (u32 row = rect.y; row < rect.y + rect.height; ++row) {
            for (u32 column = rect.x; column < rect.x + rect.width; ++column) damage.cells[row][column] = true;
        }
    }
}

[[nodiscard]] bool in_bands(const blit::RowBand* const bands, const usize count, const u32 row, const u32 column) {
    for (usize index = 0U; index < count; ++index) {
        const blit::RowBand& band = bands[index];
        if (row >= band.top && row < band.bottom && column >= band.left && column < band.right) return true;
    }
    return false;
}

// The planner's rules for one plan; `roomy` when there was room for a
// band per input, so no undamaged row may be in a band.
[[nodiscard]] bool plan_keeps_rules(const blit::RowBand* const bands, const usize count,
                                    const Damage& damage, const bool roomy) {
    for (usize index = 0U; index < count; ++index) {
        const blit::RowBand& band = bands[index];
        if (band.top >= band.bottom || band.bottom > plan_height || band.left >= band.right ||
            band.right > plan_width) {
            return false;
        }
        if (index + 1U < count && band.bottom >= bands[index + 1U].top) return false;
        if (!roomy) continue;
        for (u32 row = band.top; row < band.bottom; ++row) {
            bool any = false;
            for (u32 column = 0U; column < plan_width; ++column) any = any || damage.cells[row][column];
            if (!any) return false;
        }
    }
    for (u32 row = 0U; row < plan_height; ++row) {
        for (u32 column = 0U; column < plan_width; ++column) {
            if (damage.cells[row][column] && !in_bands(bands, count, row, column)) return false;
        }
    }
    return true;
}

// copy_bands in every format changes exactly the band pixels, converted.
[[nodiscard]] bool bands_copy_exactly(const blit::RowBand* const bands, const usize count) {
    Byte source[plan_width * plan_height * 4U];
    for (usize index = 0U; index < sizeof(source); ++index) source[index] = static_cast<Byte>(index * 29U + 5U);
    const stxlib::SurfacePixels from{source, plan_width * 4U, plan_width, plan_height};
    for (u32 format = 0U; format < 3U; ++format) {
        const usize pixel_bytes = format == 1U ? 2U : 4U;
        // Format 0 packed alike (the one-copy path) on even turns, a wider
        // stride otherwise, so both paths are taken.
        for (u32 stride_turn = 0U; stride_turn < 2U; ++stride_turn) {
            const usize row_bytes = plan_width * pixel_bytes + (stride_turn == 0U ? 0U : 4U);
            Byte target[(plan_width * 4U + 4U) * plan_height];
            std::memset(target, 0x5A, sizeof(target));
            const blit::FramebufferView to{target, row_bytes, plan_width, plan_height, format_at(format)};
            blit::copy_bands(from, to, bands, count);
            for (usize offset = 0U; offset < row_bytes * plan_height; ++offset) {
                const u32 row = static_cast<u32>(offset / row_bytes);
                const usize column_byte = offset % row_bytes;
                const u32 column = static_cast<u32>(column_byte / pixel_bytes);
                const bool inside = column_byte < plan_width * pixel_bytes && in_bands(bands, count, row, column);
                Byte expected = 0x5A;
                if (inside) {
                    const Byte* const pixel = source + (static_cast<usize>(row) * plan_width + column) * 4U;
                    if (format != 1U) {
                        expected = expected_byte(pixel, format, column_byte % 4U);
                    } else {
                        const u16 value = blit::rgb565_of(pixel[0], pixel[1], pixel[2]);
                        expected = static_cast<Byte>(column_byte % 2U == 0U ? value & 0xFFU : value >> 8U);
                    }
                }
                if (target[offset] != expected) return false;
            }
        }
    }
    return true;
}

void plan_pairs() {
    stxlib::SurfaceRect rects[400];
    const usize rect_count = plan_rects(rects);
    CHECK(rect_count == 315U);
    u32 failures = 0U;
    u32 copy_failures = 0U;
    for (usize first = 0U; first < rect_count; ++first) {
        for (usize second = 0U; second <= rect_count; ++second) {
            // second == rect_count: the first alone.
            stxlib::SurfaceRect pair[2] = {rects[first], rects[second < rect_count ? second : first]};
            const usize count = second < rect_count ? 2U : 1U;
            Damage damaged{};
            damage_of(pair, count, damaged);
            blit::RowBand bands[4] = {};
            const usize made = blit::plan_rows(pair, count, nullptr, 0U, bands, 4U);
            if (made == 0U || made > count || !plan_keeps_rules(bands, made, damaged, true)) failures += 1U;
            // The copy over a sample: every single, and one pair in 35.
            const bool sampled = second == rect_count || (first % 7U == 0U && second % 5U == 0U);
            if (sampled && !bands_copy_exactly(bands, made)) copy_failures += 1U;
        }
    }
    CHECK(failures == 0U);
    CHECK(copy_failures == 0U);
    blit::RowBand none[1] = {};
    CHECK(blit::plan_rows(rects, 0U, nullptr, 0U, none, 1U) == 0U);
    CHECK(blit::plan_rows(rects, 1U, nullptr, 0U, none, 0U) == 0U);
}

void plan_out_of_room() {
    stxlib::SurfaceRect rects[400];
    const usize rect_count = plan_rects(rects);
    u64 seed = 0x9E3779B97F4A7C15ULL;
    u32 failures = 0U;
    for (u32 sample = 0U; sample < 20000U; ++sample) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        const usize count = 3U + static_cast<usize>((seed >> 33U) % 2U);
        stxlib::SurfaceRect chosen[4] = {};
        for (usize index = 0U; index < count; ++index) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            chosen[index] = rects[(seed >> 33U) % rect_count];
        }
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        const usize capacity = 1U + static_cast<usize>((seed >> 33U) % 4U);
        Damage damaged{};
        damage_of(chosen, count, damaged);
        blit::RowBand bands[4] = {};
        const usize made = blit::plan_rows(chosen, count, nullptr, 0U, bands, capacity);
        if (made == 0U || made > capacity || !plan_keeps_rules(bands, made, damaged, capacity >= count)) {
            failures += 1U;
        }
        if (sample % 16U == 0U && !bands_copy_exactly(bands, made)) failures += 1U;
    }
    CHECK(failures == 0U);
}

// Two pages, as present flips them: each frame changes the shadow in its
// rectangle, copies its plan (carrying the last frame's bands) into the
// hidden page and shows it. The page shown always equals the shadow.
void pages_flipped() {
    stxlib::SurfaceRect rects[400];
    const usize rect_count = plan_rects(rects);
    constexpr usize row_bytes = plan_width * 4U;
    u32 failures = 0U;
    for (usize first = 0U; first < rect_count; ++first) {
        for (usize second = 0U; second < rect_count; ++second) {
            Byte shadow[plan_width * plan_height * 4U];
            for (usize index = 0U; index < sizeof(shadow); ++index) shadow[index] = static_cast<Byte>(index);
            Byte pages[2][plan_width * plan_height * 4U];
            std::memcpy(pages[0], shadow, sizeof(shadow));
            std::memcpy(pages[1], shadow, sizeof(shadow));
            u32 shown = 0U;
            blit::RowBand previous[4] = {};
            usize previous_count = 0U;
            const stxlib::SurfaceRect frames[3] = {rects[first], rects[second], rects[first]};
            for (u32 frame = 0U; frame < 3U; ++frame) {
                const stxlib::SurfaceRect& rect = frames[frame];
                for (u32 row = rect.y; row < rect.y + rect.height; ++row) {
                    for (u32 column = rect.x; column < rect.x + rect.width; ++column) {
                        for (u32 channel = 0U; channel < 4U; ++channel) {
                            shadow[(row * plan_width + column) * 4U + channel] =
                                static_cast<Byte>(0x80U + frame * 16U + channel);
                        }
                    }
                }
                blit::RowBand bands[4] = {};
                const usize made = blit::plan_rows(&rect, 1U, previous, previous_count, bands, 4U);
                const u32 hidden = 1U - shown;
                const stxlib::SurfacePixels from{shadow, row_bytes, plan_width, plan_height};
                const blit::FramebufferView to{pages[hidden], row_bytes, plan_width, plan_height,
                                               blit::FramebufferFormat::bgrx8888};
                blit::copy_bands(from, to, bands, made);
                shown = hidden;
                previous_count = blit::plan_rows(&rect, 1U, nullptr, 0U, previous, 4U);
                if (std::memcmp(pages[shown], shadow, sizeof(shadow)) != 0) failures += 1U;
            }
        }
    }
    CHECK(failures == 0U);
}

// ---- the public API where the family has no surface ---------------------------

void open_where_unsupported() {
    // Where the capability says no surface (a family without one, or a
    // Linux build without the kernel's headers), the built backend agrees.
    if (!stxlib::capability_supported(stxlib::Capability::display_surface)) {
        stxlib::OperationResult<stxlib::Surface> opened = stxlib::open_surface();
        CHECK(opened.failed());
        if (opened.failed()) CHECK((*opened.error()).kind() == stxlib::ErrorKind::unsupported);
        // The claim was given back: a second try fails the same way, not busy.
        stxlib::OperationResult<stxlib::Surface> again = stxlib::open_surface();
        CHECK(again.failed());
        if (again.failed()) CHECK((*again.error()).kind() == stxlib::ErrorKind::unsupported);
    }
    CHECK(stxlib::capability_name(stxlib::Capability::display_surface) == stxlib::TextView("display_surface"));
}

} // namespace

int main() {
    keys_table();
    keys_modifiers();
    keys_text();
    tracker_sequences();
    tracker_other_devices();
    touch_sequences();
    touch_lost_device();
    decode_recorded();
    absolute_mapping();
    blit_within();
    blit_copies();
    blit_rgb565_all();
    plan_pairs();
    plan_out_of_room();
    pages_flipped();
    open_where_unsupported();
    return stxlib_tests::finish("surface_tests");
}
