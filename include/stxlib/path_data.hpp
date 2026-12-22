#pragma once

// stxlib::path_data: the one reader of SVG path data (the `d` attribute of
// an SVG path, and the theme language's `clip-path: path()`). It turns the
// text into verbs and points; it knows no document, no style and no
// painter. Moved from GUI.Forms' theme language (SvgPathReader,
// theme_material_lowering.cpp) for the SVG reader stx_svg (owner,
// 2026-12-02: "yes on move", "accepted on increasing the cap"): the same
// grammar and the same arc lowering, with no point cap of its own. A caller
// keeps its own cap on what it stores (the theme's MaterialClipPath does).
//
// The grammar (SVG 1.1 section 8.3, SVG 2 section 9.3): M, L, H, V, C, S,
// Q, T, A, Z, each absolute or relative, a command repeating over further
// coordinates, a move's further pairs as lines. Separators are white space
// and at most one comma; a number may follow another with no separator
// where its sign or point ends the one before ("M10-5", "0.5.5"). An arc's
// two flags are single characters '0' or '1' and need no separator.
//
// Numbers: an optional sign, digits with an optional point, and an optional
// exponent, read correctly rounded to double by stxlib::parse_double
// (numeric_text.hpp), whatever the digit count. A number whose magnitude
// overflows a double is a syntax error.
//
// Lowering, so that a consumer sees only five verbs:
// - H and V are lines; S and T are a cubic and a quadratic whose first
//   control point is the previous curve's last control point reflected
//   about the current point (the current point itself after any other
//   command), as SVG defines them;
// - an arc becomes cubic Béziers by the SVG endpoint-to-centre conversion
//   (SVG 1.1 F.6.5; radii scaled up when too small, a zero radius a line,
//   equal endpoints nothing) and a fixed subdivision: n = ceil(|sweep| /
//   90 degrees) equal pieces (1 to 4; a sweep within 1e-9 radians above a
//   multiple of 90 degrees takes the lower count), each the cubic with
//   handles 4/3 tan(piece / 4) of the radius, its last end the arc's exact
//   end. STXlib's own trigonometry (math.hpp) throughout, so the points
//   have the same bits on every host;
// - a command other than M right after Z starts its subpath at the closed
//   subpath's start: an explicit move there is written first (SVG 1.1
//   8.3.3), so every contour a consumer sees begins with a move.
//
// Errors. SVG renders a path up to its first error (SVG 1.1 F.2); so the
// reader stops at the first error and reports it, with what it wrote before
// it: whole commands only (a command is written completely or not at all),
// and the byte offset of the error. A consumer that refuses a path with an
// error (the theme language) refuses; one that draws what came before it
// (the SVG reader) draws that.
//
// Bounds. measure() runs the same reader and counts what read() would
// write, so a caller sizes its storage exactly before reading (house
// style, section 6). read() writes into storage the caller gives; a path
// that does not fit stops with storage_exceeded at the command that did
// not fit, having written the commands before it. Nothing allocates,
// nothing recurses, and every look-ahead is checked against the end of the
// text.

#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

namespace stxlib::path_data {

// The verbs a path is written in. The values are GUI.Forms' PaintPathVerb
// values for the same verbs (4 is its arc_to, which the reader never
// writes, since arcs are lowered to cubics), so a consumer that stores the
// paint list's verbs copies them without a table.
enum class Verb : u8 {
    move = 0,
    line = 1,
    quadratic = 2,
    cubic = 3,
    close = 5,
};

// The points each verb takes, in order: move and line their end, quadratic
// its control and end, cubic its two controls and end, close none.
struct points_of_t final {
    [[nodiscard]] constexpr u32 operator()(const Verb verb) const noexcept {
        switch (verb) {
        case Verb::move:
        case Verb::line: return 1U;
        case Verb::quadratic: return 2U;
        case Verb::cubic: return 3U;
        case Verb::close:
        default: break;
        }
        return 0U;
    }
};
inline constexpr points_of_t points_of{};

// A point in the path's own coordinates (the text's units; y down, as
// SVG's user space).
struct Point final {
    double x{0.0};
    double y{0.0};

    [[nodiscard]] constexpr bool operator==(const Point& other) const noexcept {
        return x == other.x && y == other.y;
    }
    [[nodiscard]] constexpr bool operator!=(const Point& other) const noexcept {
        const bool equal = *this == other;
        return !equal;
    }
};

enum class Problem : u8 {
    none = 0,
    // Not SVG path data at `error_offset`: a missing number or flag, a
    // stray character, a number that overflows, a point past the largest
    // double (a relative step, a reflected control, an arc), coordinates
    // after Z with no command, or a path that does not start with a move.
    // Every point of a read is finite.
    syntax = 1,
    // read() only: the command at `error_offset` did not fit the storage.
    storage_exceeded = 2,
};

// A stable lower-case name ("syntax"), for messages; "unknown" outside the
// set.
struct problem_name_t final {
    [[nodiscard]] const char* operator()(Problem problem) const noexcept;
};
inline constexpr problem_name_t problem_name{};

// What a measure or a read found: the verbs and points written (or, for
// measure, that read would write) up to the end or up to the first error,
// and where that error is. An empty text is a syntax error at offset 0
// with nothing written. Fields of the problem it does not have are zero.
struct Result final {
    Problem problem{Problem::none};
    usize verb_count{0};
    usize point_count{0};
    // The byte offset of the first error in the text; 0 with no problem.
    usize error_offset{0};

    [[nodiscard]] bool succeeded() const noexcept { return problem == Problem::none; }
};

// Counts what read() writes for `text`, writing nothing. Its counts and its
// problem are read()'s with storage large enough (storage_exceeded never
// comes from measure).
struct measure_t final {
    [[nodiscard]] Result operator()(View<char> text) const noexcept;
};
inline constexpr measure_t measure{};

// Reads `text` into `verbs` and `points` from their starts. The storage
// must not overlap `text`. On any problem the first verb_count verbs and
// point_count points hold the whole commands read before it; the rest of
// the storage is left as it was.
struct read_t final {
    [[nodiscard]] Result operator()(View<char> text, MutableView<Verb> verbs, MutableView<Point> points) const noexcept;
};
inline constexpr read_t read{};

} // namespace stxlib::path_data
