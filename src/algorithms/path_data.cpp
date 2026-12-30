// stxlib::path_data (include/stxlib/path_data.hpp): the SVG path data
// reader, moved from GUI.Forms' theme language (SvgPathReader in
// src/core/theme_language/material/theme_material_lowering.cpp at
// checkpoint/2026-12-05-dogfood-3). The grammar, the S and T reflection and
// the arc lowering are that reader's, unchanged; what changed: no point cap
// (the caller keeps its own), numbers of any length read correctly rounded
// through parse_double (the old reader refused more than 15 significant
// digits), whole commands staged before they are written, the implicit
// move after a close, and a counting mode for measure().

#include "stxlib/path_data.hpp"

#include "stxlib/math.hpp"
#include "stxlib/numeric_text.hpp"
#include "stxlib/text_view.hpp"
#include "stxlib/view.hpp"

#include <cmath>

namespace stxlib::path_data {
namespace {

// The most one command writes: an implicit move after a close, then an arc
// of four cubic pieces.
constexpr u32 staged_verb_capacity = 5U;
constexpr u32 staged_point_capacity = 13U;

// The arc pieces' limit and slack (the subdivision rule in path_data.hpp).
constexpr double arc_piece_limit = 1.5707963267948966192; // 90 degrees
constexpr double arc_piece_slack = 1.0e-9;
constexpr double whole_turn = 2.0 * 3.14159265358979323846;

// One command's verbs and points, written to the storage together or not at
// all.
struct Staged final {
    Verb verbs[staged_verb_capacity]{};
    Point points[staged_point_capacity]{};
    u32 verb_count{0};
    u32 point_count{0};

    // Requirement: room for the verb and its points (the capacities above
    // hold the largest command).
    void add(const Verb verb, const View<Point> operands) noexcept {
        const u32 taken = points_of(verb);
        STXLIB_REQUIRE(taken <= operands.count(), "path_data: a command with fewer points than its verb takes");
        verbs[verb_count] = verb;
        verb_count = verb_count + 1U;
        for (u32 index = 0U; index < taken; ++index) {
            points[point_count] = operands[index];
            point_count = point_count + 1U;
        }
    }
};

[[nodiscard]] bool is_separator(const char character) noexcept {
    const bool separator = character == ' ' || character == '\t' || character == '\n' || character == '\r' ||
                           character == '\f' || character == ',';
    return separator;
}

[[nodiscard]] bool is_digit(const char character) noexcept {
    return character >= '0' && character <= '9';
}

[[nodiscard]] bool is_letter(const char character) noexcept {
    return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z');
}

class Reader final {
public:
    // Counting when `counting`: nothing is written and the storage is not
    // read.
    Reader(const View<char> text, const MutableView<Verb> verbs, const MutableView<Point> points,
           const bool counting) noexcept
        : text_(text), verbs_(verbs), points_(points), counting_(counting) {}

    [[nodiscard]] Result run() noexcept;

private:
    void skip_separators() noexcept;
    [[nodiscard]] bool at_number() const noexcept;
    [[nodiscard]] bool read_number(double& value) noexcept;
    [[nodiscard]] bool read_pair(Point& point) noexcept;
    [[nodiscard]] bool read_flag(bool& flag) noexcept;
    void stage_arc(Point radii, double rotation_degrees, bool large_arc, bool sweep, Point end,
                   Staged& staged) const noexcept;
    // Writes `staged` whole; false (writing nothing) when it does not fit.
    [[nodiscard]] bool commit(const Staged& staged) noexcept;
    // The read stopped by `problem` at the current offset, or at `offset`
    // (the command a problem belongs to, for one found after its letter).
    [[nodiscard]] Result stopped(Problem problem) const noexcept;
    [[nodiscard]] Result stopped_at(Problem problem, usize offset) const noexcept;
    [[nodiscard]] char at(const usize index) const noexcept { return text_.data()[index]; }

    View<char> text_;
    MutableView<Verb> verbs_;
    MutableView<Point> points_;
    bool counting_;
    usize at_{0};
    usize verb_count_{0};
    usize point_count_{0};
    Point current_{};
    Point start_{};
    // The last control point of the previous command when it was a cubic
    // (C or S) or a quadratic (Q or T), for S and T to reflect.
    Point last_cubic_control_{};
    Point last_quadratic_control_{};
    bool after_cubic_{false};
    bool after_quadratic_{false};
    // The last command was a close: a drawing command next starts at
    // start_ with an explicit move.
    bool closed_{false};
};

void Reader::skip_separators() noexcept {
    while (at_ < text_.count() && is_separator(at(at_))) at_ = at_ + 1U;
}

bool Reader::at_number() const noexcept {
    if (at_ >= text_.count()) return false;
    const char character = at(at_);
    const bool starts = is_digit(character) || character == '.' || character == '-' || character == '+';
    return starts;
}

// The number's extent first (the grammar above), then its value correctly
// rounded by parse_double over exactly those bytes.
bool Reader::read_number(double& value) noexcept {
    skip_separators();
    const usize start = at_;
    usize cursor = at_;
    const usize end = text_.count();
    if (cursor < end && (at(cursor) == '-' || at(cursor) == '+')) cursor = cursor + 1U;
    bool digits = false;
    while (cursor < end && is_digit(at(cursor))) {
        digits = true;
        cursor = cursor + 1U;
    }
    if (cursor < end && at(cursor) == '.') {
        cursor = cursor + 1U;
        while (cursor < end && is_digit(at(cursor))) {
            digits = true;
            cursor = cursor + 1U;
        }
    }
    if (!digits) return false;
    if (cursor < end && (at(cursor) == 'e' || at(cursor) == 'E')) {
        cursor = cursor + 1U;
        if (cursor < end && (at(cursor) == '-' || at(cursor) == '+')) cursor = cursor + 1U;
        bool exponent_digits = false;
        while (cursor < end && is_digit(at(cursor))) {
            exponent_digits = true;
            cursor = cursor + 1U;
        }
        if (!exponent_digits) return false;
    }
    // ASCII sign, digits, point and exponent letters: well-formed UTF-8.
    const TextView number = detail::TextViewAccess::adopt_validated(text_.data() + start, cursor - start);
    const text::Parsed<double> parsed = text::parse_double(number);
    const double* const read = parsed.value();
    if (read == nullptr) return false;
    value = *read;
    at_ = cursor;
    return true;
}

bool Reader::read_pair(Point& point) noexcept {
    double x = 0.0;
    double y = 0.0;
    if (!read_number(x)) return false;
    if (!read_number(y)) return false;
    point = Point{x, y};
    return true;
}

bool Reader::read_flag(bool& flag) noexcept {
    skip_separators();
    if (at_ >= text_.count()) return false;
    const char character = at(at_);
    if (character != '0' && character != '1') return false;
    flag = character == '1';
    at_ = at_ + 1U;
    return true;
}

void Reader::stage_arc(const Point radii, const double rotation_degrees, const bool large_arc, const bool sweep,
                       const Point end, Staged& staged) const noexcept {
    const Point begin = current_;
    if (begin == end) return;
    double radius_x = std::fabs(radii.x);
    double radius_y = std::fabs(radii.y);
    if (radius_x == 0.0 || radius_y == 0.0) {
        staged.add(Verb::line, View<Point>(&end, 1));
        return;
    }
    double sine = 0.0;
    double cosine = 0.0;
    math::sincosd(rotation_degrees, sine, cosine);
    // The endpoints' half difference in the ellipse's own axes (SVG F.6.5),
    // divided by its larger part, so it is at most sqrt(2) whatever the
    // coordinates; the geometry below is worked on the ellipse's unit
    // circle, where every quantity is bounded, and no square of a radius
    // or a coordinate is formed.
    const double half_x = begin.x * 0.5 - end.x * 0.5;
    const double half_y = begin.y * 0.5 - end.y * 0.5;
    const double chord_scale = std::fabs(half_x) > std::fabs(half_y) ? std::fabs(half_x) : std::fabs(half_y);
    if (chord_scale == 0.0) {
        staged.add(Verb::line, View<Point>(&end, 1));
        return;
    }
    const double scaled_x = half_x / chord_scale;
    const double scaled_y = half_y / chord_scale;
    const double turned_x = cosine * scaled_x + sine * scaled_y;
    const double turned_y = -sine * scaled_x + cosine * scaled_y;
    // The half chord on the unit circle. Radii so far from the chord's
    // size that a double cannot hold the ratio (or both so large that the
    // chord vanishes beside them) leave no arc to draw: a line, as zero
    // radii are. The ratios are decided before they multiply anything, so
    // no 0 * inf forms (a turned part is exactly 0 for a chord along an
    // axis): unit_x and unit_y are never NaN, and every quantity below,
    // the piece count included, is bounded.
    const double ratio_x = chord_scale / radius_x;
    const double ratio_y = chord_scale / radius_y;
    if (!std::isfinite(ratio_x) || !std::isfinite(ratio_y)) {
        staged.add(Verb::line, View<Point>(&end, 1));
        return;
    }
    double unit_x = turned_x * ratio_x;
    double unit_y = turned_y * ratio_y;
    const double unit_scale = std::fabs(unit_x) > std::fabs(unit_y) ? std::fabs(unit_x) : std::fabs(unit_y);
    if (!std::isfinite(unit_scale) || unit_scale == 0.0) {
        staged.add(Verb::line, View<Point>(&end, 1));
        return;
    }
    const double unit_reach =
        unit_scale * std::sqrt((unit_x / unit_scale) * (unit_x / unit_scale) + (unit_y / unit_scale) * (unit_y / unit_scale));
    // The centre on the unit circle, at most 1 from the chord's middle.
    double centre_unit_x = 0.0;
    double centre_unit_y = 0.0;
    if (unit_reach >= 1.0) {
        // Radii too small for the chord grow until it is a diameter.
        radius_x = radius_x * unit_reach;
        radius_y = radius_y * unit_reach;
        // A radius a double cannot hold once grown: no arc to draw, a line.
        if (!std::isfinite(radius_x) || !std::isfinite(radius_y)) {
            staged.add(Verb::line, View<Point>(&end, 1));
            return;
        }
        unit_x = unit_x / unit_reach;
        unit_y = unit_y / unit_reach;
    } else {
        const double side = large_arc == sweep ? -1.0 : 1.0;
        const double offset = side * std::sqrt(1.0 - unit_reach * unit_reach);
        centre_unit_x = offset * unit_y / unit_reach;
        centre_unit_y = -offset * unit_x / unit_reach;
    }
    const double centre_turned_x = radius_x * centre_unit_x;
    const double centre_turned_y = radius_y * centre_unit_y;
    const Point centre{cosine * centre_turned_x - sine * centre_turned_y + (begin.x * 0.5 + end.x * 0.5),
                       sine * centre_turned_x + cosine * centre_turned_y + (begin.y * 0.5 + end.y * 0.5)};
    const double start_x = unit_x - centre_unit_x;
    const double start_y = unit_y - centre_unit_y;
    const double end_x = -unit_x - centre_unit_x;
    const double end_y = -unit_y - centre_unit_y;
    const double start_angle = math::atan2(start_y, start_x);
    // Within one turn by construction, so the piece count is 1 to 4.
    double sweep_angle = math::atan2(start_x * end_y - start_y * end_x, start_x * end_x + start_y * end_y);
    if (!sweep && sweep_angle > 0.0) sweep_angle = sweep_angle - whole_turn;
    if (sweep && sweep_angle < 0.0) sweep_angle = sweep_angle + whole_turn;
    double pieces_wanted = std::ceil(std::fabs(sweep_angle) / arc_piece_limit - arc_piece_slack);
    if (pieces_wanted < 1.0) pieces_wanted = 1.0;
    if (pieces_wanted > 4.0) pieces_wanted = 4.0;
    const u32 pieces = static_cast<u32>(pieces_wanted);
    const double piece = sweep_angle / static_cast<double>(pieces);
    const double handle = 4.0 / 3.0 * math::tan(piece * 0.25);
    // Every piece is placed before any is staged: a point a double cannot
    // hold (radii near its limit, turned and moved) leaves a line instead.
    Point pieces_placed[4][3]{};
    for (u32 index = 0U; index < pieces; ++index) {
        const double from = start_angle + piece * static_cast<double>(index);
        const double to = from + piece;
        double from_sin = 0.0;
        double from_cos = 0.0;
        math::sincos(from, from_sin, from_cos);
        double to_sin = 0.0;
        double to_cos = 0.0;
        math::sincos(to, to_sin, to_cos);
        // On the unit circle, then onto the ellipse: scaled, turned, moved.
        const Point unit[3] = {Point{from_cos - handle * from_sin, from_sin + handle * from_cos},
                               Point{to_cos + handle * to_sin, to_sin - handle * to_cos}, Point{to_cos, to_sin}};
        Point placed[3]{};
        for (u32 point = 0U; point < 3U; ++point) {
            const double across = radius_x * unit[point].x;
            const double down = radius_y * unit[point].y;
            placed[point] = Point{centre.x + cosine * across - sine * down, centre.y + sine * across + cosine * down};
        }
        if (index + 1U == pieces) placed[2] = end;
        for (u32 point = 0U; point < 3U; ++point) {
            if (!std::isfinite(placed[point].x) || !std::isfinite(placed[point].y)) {
                staged.add(Verb::line, View<Point>(&end, 1));
                return;
            }
            pieces_placed[index][point] = placed[point];
        }
    }
    for (u32 index = 0U; index < pieces; ++index) staged.add(Verb::cubic, View<Point>(pieces_placed[index]));
}

bool Reader::commit(const Staged& staged) noexcept {
    if (!counting_) {
        const bool fits = staged.verb_count <= verbs_.count() - verb_count_ &&
                          staged.point_count <= points_.count() - point_count_;
        if (!fits) return false;
        Verb* const verb_out = verbs_.data() + verb_count_;
        for (u32 index = 0U; index < staged.verb_count; ++index) verb_out[index] = staged.verbs[index];
        Point* const point_out = points_.data() + point_count_;
        for (u32 index = 0U; index < staged.point_count; ++index) point_out[index] = staged.points[index];
    }
    verb_count_ = verb_count_ + staged.verb_count;
    point_count_ = point_count_ + staged.point_count;
    return true;
}

Result Reader::stopped(const Problem problem) const noexcept {
    const Result result = stopped_at(problem, at_);
    return result;
}

Result Reader::stopped_at(const Problem problem, const usize offset) const noexcept {
    Result result{};
    result.problem = problem;
    result.verb_count = verb_count_;
    result.point_count = point_count_;
    result.error_offset = offset;
    return result;
}

Result Reader::run() noexcept {
    char command = '\0';
    skip_separators();
    while (at_ < text_.count()) {
        // Where this command starts: its letter, or the first number of an
        // implicit repeat. A path that does not start with a move, and a
        // command that does not fit the storage, stop here.
        const usize command_start = at_;
        const char character = at(at_);
        if (is_letter(character)) {
            command = character;
            at_ = at_ + 1U;
        } else if (command == '\0' || !at_number()) {
            return stopped(Problem::syntax);
        } else if (command == 'Z' || command == 'z') {
            // Coordinates after a close need a command of their own.
            return stopped(Problem::syntax);
        }
        const bool relative = command >= 'a' && command <= 'z';
        const char upper = relative ? static_cast<char>(command - 'a' + 'A') : command;
        if (verb_count_ == 0U && upper != 'M') return stopped_at(Problem::syntax, command_start);
        Staged staged{};
        // A drawing command after a close starts at the closed subpath's
        // start (SVG 1.1 8.3.3).
        if (closed_ && upper != 'M' && upper != 'Z') {
            staged.add(Verb::move, View<Point>(&start_, 1));
            current_ = start_;
        }
        const Point origin = relative ? current_ : Point{0.0, 0.0};
        Point points[3]{};
        bool cubic = false;
        bool quadratic = false;
        Point next_current = current_;
        bool closes = false;
        switch (upper) {
        case 'M': {
            if (!read_pair(points[0])) return stopped(Problem::syntax);
            points[0] = Point{origin.x + points[0].x, origin.y + points[0].y};
            staged.add(Verb::move, View<Point>(points));
            next_current = points[0];
            // Further pairs after a move are lines.
            command = relative ? 'l' : 'L';
            break;
        }
        case 'L': {
            if (!read_pair(points[0])) return stopped(Problem::syntax);
            points[0] = Point{origin.x + points[0].x, origin.y + points[0].y};
            staged.add(Verb::line, View<Point>(points));
            next_current = points[0];
            break;
        }
        case 'H': {
            double x = 0.0;
            if (!read_number(x)) return stopped(Problem::syntax);
            points[0] = Point{origin.x + x, current_.y};
            staged.add(Verb::line, View<Point>(points));
            next_current = points[0];
            break;
        }
        case 'V': {
            double y = 0.0;
            if (!read_number(y)) return stopped(Problem::syntax);
            points[0] = Point{current_.x, origin.y + y};
            staged.add(Verb::line, View<Point>(points));
            next_current = points[0];
            break;
        }
        case 'Q':
        case 'T': {
            const bool smooth = upper == 'T';
            u32 first = 0U;
            if (smooth) {
                // The previous quadratic's control reflected about the
                // current point, or the current point.
                points[0] = current_;
                if (after_quadratic_) {
                    points[0] = Point{2.0 * current_.x - last_quadratic_control_.x,
                                      2.0 * current_.y - last_quadratic_control_.y};
                }
                first = 1U;
            }
            for (u32 index = first; index < 2U; ++index) {
                if (!read_pair(points[index])) return stopped(Problem::syntax);
                points[index] = Point{origin.x + points[index].x, origin.y + points[index].y};
            }
            staged.add(Verb::quadratic, View<Point>(points));
            last_quadratic_control_ = points[0];
            next_current = points[1];
            quadratic = true;
            break;
        }
        case 'C':
        case 'S': {
            const bool smooth = upper == 'S';
            u32 first = 0U;
            if (smooth) {
                points[0] = current_;
                if (after_cubic_) {
                    points[0] = Point{2.0 * current_.x - last_cubic_control_.x,
                                      2.0 * current_.y - last_cubic_control_.y};
                }
                first = 1U;
            }
            for (u32 index = first; index < 3U; ++index) {
                if (!read_pair(points[index])) return stopped(Problem::syntax);
                points[index] = Point{origin.x + points[index].x, origin.y + points[index].y};
            }
            staged.add(Verb::cubic, View<Point>(points));
            last_cubic_control_ = points[1];
            next_current = points[2];
            cubic = true;
            break;
        }
        case 'A': {
            Point radii{};
            double rotation = 0.0;
            bool large_arc = false;
            bool sweep = false;
            Point end{};
            if (!read_pair(radii) || !read_number(rotation)) return stopped(Problem::syntax);
            if (!read_flag(large_arc) || !read_flag(sweep) || !read_pair(end)) return stopped(Problem::syntax);
            end = Point{origin.x + end.x, origin.y + end.y};
            stage_arc(radii, rotation, large_arc, sweep, end, staged);
            next_current = end;
            break;
        }
        case 'Z':
            staged.add(Verb::close, View<Point>());
            next_current = start_;
            closes = true;
            break;
        default: return stopped(Problem::syntax);
        }
        // A point the text names but a double cannot hold (a relative
        // step past the largest double) is not path data, like a number
        // that overflows; so every point read is finite.
        for (u32 index = 0U; index < staged.point_count; ++index) {
            if (!std::isfinite(staged.points[index].x) || !std::isfinite(staged.points[index].y)) {
                return stopped_at(Problem::syntax, command_start);
            }
        }
        if (!commit(staged)) return stopped_at(Problem::storage_exceeded, command_start);
        if (upper == 'M') start_ = next_current;
        current_ = next_current;
        closed_ = closes;
        after_cubic_ = cubic;
        after_quadratic_ = quadratic;
        skip_separators();
    }
    if (verb_count_ == 0U) return stopped(Problem::syntax);
    Result result{};
    result.verb_count = verb_count_;
    result.point_count = point_count_;
    return result;
}

} // namespace

const char* problem_name_t::operator()(const Problem problem) const noexcept {
    switch (problem) {
    case Problem::none: return "none";
    case Problem::syntax: return "syntax";
    case Problem::storage_exceeded: return "storage_exceeded";
    default: break;
    }
    return "unknown";
}

Result measure_t::operator()(const View<char> text) const noexcept {
    Reader reader(text, MutableView<Verb>(), MutableView<Point>(), true);
    const Result result = reader.run();
    return result;
}

Result read_t::operator()(const View<char> text, const MutableView<Verb> verbs, const MutableView<Point> points) const noexcept {
    Reader reader(text, verbs, points, false);
    const Result result = reader.run();
    return result;
}

} // namespace stxlib::path_data
