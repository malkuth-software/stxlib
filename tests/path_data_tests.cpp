// Tests of stxlib::path_data (include/stxlib/path_data.hpp): the grammar
// (absolute and relative commands, H and V, a move's further pairs, numbers
// run together, flags without separators, long and exponent numbers), the
// S and T reflection, the arc lowering's fixed subdivision (the theme
// language's own cases, moved with the reader), the implicit move after a
// close, arcs at the ends of the double's range (finite points, one line or
// one to four cubics), the first error with the whole commands before it, measure's
// counts equal to read's, and storage refusal at a command boundary.

#include "stxlib/path_data.hpp"

#include "test_support.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <string_view>
#include <vector>

namespace {

using stxlib::MutableView;
using stxlib::usize;
using stxlib::View;
using stxlib::path_data::Point;
using stxlib::path_data::Problem;
using stxlib::path_data::Result;
using stxlib::path_data::Verb;

View<char> bytes_of(const std::string_view text) {
    const View<char> result(text.data(), text.size());
    return result;
}

// A path read whole into storage measure() sized.
struct ReadPath final {
    Result measured{};
    Result result{};
    std::vector<Verb> verbs;
    std::vector<Point> points;
};

ReadPath read_text(const std::string_view text) {
    ReadPath path{};
    path.measured = stxlib::path_data::measure(bytes_of(text));
    path.verbs.resize(path.measured.verb_count);
    path.points.resize(path.measured.point_count);
    const MutableView<Verb> verbs(path.verbs.data(), path.verbs.size());
    const MutableView<Point> points(path.points.data(), path.points.size());
    path.result = stxlib::path_data::read(bytes_of(text), verbs, points);
    return path;
}

bool same_counts(const Result& left, const Result& right) {
    return left.problem == right.problem && left.verb_count == right.verb_count &&
           left.point_count == right.point_count && left.error_offset == right.error_offset;
}

bool near(const double value, const double expected) {
    return std::fabs(value - expected) < 1e-9;
}

void test_commands() {
    // The theme language's case: relative and absolute commands, H and V, a
    // move's further pair as a line, curves, and decimals without a leading
    // digit or with an exponent.
    const ReadPath path = read_text("M1e1,0 h 10 V.5e1 l-5 5 Q 0 10 0 5 c 0 -1 1 -2 2 -2 z");
    CHECK(path.result.succeeded());
    CHECK(same_counts(path.measured, path.result));
    const std::vector<Verb> verbs{Verb::move, Verb::line, Verb::line, Verb::line, Verb::quadratic, Verb::cubic,
                                  Verb::close};
    const std::vector<Point> points{Point{10.0, 0.0}, Point{20.0, 0.0}, Point{20.0, 5.0}, Point{15.0, 10.0},
                                    Point{0.0, 10.0}, Point{0.0, 5.0},  Point{0.0, 4.0},  Point{1.0, 3.0},
                                    Point{2.0, 3.0}};
    CHECK(path.verbs == verbs);
    CHECK(path.points == points);

    // A move's further pairs are lines, relative to the point before.
    const ReadPath moved = read_text("m 1 1 2 0 0 2");
    const std::vector<Point> moved_points{Point{1.0, 1.0}, Point{3.0, 1.0}, Point{3.0, 3.0}};
    CHECK(moved.result.succeeded() && moved.points == moved_points);
    CHECK(moved.verbs.size() == 3U && moved.verbs[1] == Verb::line && moved.verbs[2] == Verb::line);

    // Numbers run together where a sign or a second point ends one.
    const ReadPath packed = read_text("M10-5L0.5.5");
    const std::vector<Point> packed_points{Point{10.0, -5.0}, Point{0.5, 0.5}};
    CHECK(packed.result.succeeded() && packed.points == packed_points);

    // More than 15 significant digits read correctly rounded (the old
    // reader refused them).
    const ReadPath long_digits = read_text("M 0.1234567890123456789 1e-3");
    CHECK(long_digits.result.succeeded() && long_digits.points.size() == 1U);
    if (long_digits.points.size() == 1U) {
        CHECK(long_digits.points[0].x == 0.1234567890123456789);
        CHECK(long_digits.points[0].y == 0.001);
    }
}

void test_smooth_curves() {
    const ReadPath path = read_text("M0 0 C 0 10 10 10 10 0 S 20 -10 20 0 Q 25 10 30 0 T 40 0 Z");
    CHECK(path.result.succeeded());
    const std::vector<Verb> verbs{Verb::move, Verb::cubic, Verb::cubic, Verb::quadratic, Verb::quadratic,
                                  Verb::close};
    const std::vector<Point> points{Point{0.0, 0.0},   Point{0.0, 10.0},  Point{10.0, 10.0}, Point{10.0, 0.0},
                                    Point{10.0, -10.0}, Point{20.0, -10.0}, Point{20.0, 0.0},  Point{25.0, 10.0},
                                    Point{30.0, 0.0},  Point{35.0, -10.0}, Point{40.0, 0.0}};
    CHECK(path.verbs == verbs);
    CHECK(path.points == points);
    // S after a line reflects nothing: its first control is the current
    // point.
    const ReadPath plain = read_text("M0 0 L 5 5 S 10 0 15 5");
    CHECK(plain.result.succeeded() && plain.points.size() == 5U);
    if (plain.points.size() == 5U) CHECK(plain.points[2] == (Point{5.0, 5.0}));
}

void test_arcs() {
    // A half turn of radius 10 from (0, 0) to (20, 0), clockwise on screen:
    // two quarter pieces through (10, -10), ending exactly at (20, 0); the
    // flags may be written without separators.
    const std::array<std::string_view, 2> texts{"M 0 0 A 10 10 0 0 1 20 0 Z", "M0 0a10 10 0 0120 0z"};
    for (const std::string_view text : texts) {
        const ReadPath path = read_text(text);
        CHECK(path.result.succeeded());
        const std::vector<Verb> verbs{Verb::move, Verb::cubic, Verb::cubic, Verb::close};
        CHECK(path.verbs == verbs);
        CHECK(path.points.size() == 7U);
        if (path.points.size() != 7U) continue;
        CHECK(near(path.points[3].x, 10.0) && near(path.points[3].y, -10.0));
        CHECK(path.points[6].x == 20.0 && path.points[6].y == 0.0);
        // 4/3 tan(22.5 degrees) of the radius.
        const double handle = 0.55228474983079339840 * 10.0;
        CHECK(near(path.points[1].y, -handle) && near(path.points[1].x, 0.0));
    }
    // A zero radius draws a line; equal endpoints draw nothing.
    const ReadPath flat = read_text("M 0 0 A 0 5 0 0 1 10 0 A 5 5 0 0 1 10 0 L 0 10 Z");
    const std::vector<Verb> flat_verbs{Verb::move, Verb::line, Verb::line, Verb::close};
    CHECK(flat.result.succeeded() && flat.verbs == flat_verbs);
    // A full circle of two arcs takes four pieces of a quarter each.
    const ReadPath circle = read_text("M 0 10 A 10 10 0 1 1 20 10 A 10 10 0 1 1 0 10");
    CHECK(circle.result.succeeded() && circle.verbs.size() == 5U);
}

// The class: an arc's geometry formed from radii and chords at the ends of
// the double's range, where a ratio a double cannot hold may meet a part
// that is exactly 0 (a chord along an axis) and form 0 * inf. Whatever the
// sizes, an arc lowers to one line or one to four cubics ending exactly at
// its end, and every point written is finite. The negative control: the
// sweep's own ordinary sizes must reach the cubic path, so the sweep is not
// passing on lines alone.
bool all_finite(const std::vector<Point>& points) {
    for (const Point point : points) {
        if (!std::isfinite(point.x) || !std::isfinite(point.y)) return false;
    }
    return true;
}

void test_arc_extremes() {
    const std::array<double, 7> sizes{1e-300, 1e-150, 1e-10, 1.0, 1e10, 1e150, 1e300};
    const std::array<std::string_view, 2> rotations{"0", "90"};
    const std::array<std::string_view, 2> flags{"0 0", "1 1"};
    usize cubic_arcs = 0U;
    usize line_arcs = 0U;
    for (const double radius_x : sizes) {
        for (const double radius_y : sizes) {
            for (const double chord : sizes) {
                for (usize axis = 0U; axis < 3U; ++axis) {
                    for (const std::string_view rotation : rotations) {
                        for (const std::string_view flag : flags) {
                            const double end_x = axis == 1U ? 0.0 : chord;
                            const double end_y = axis == 0U ? 0.0 : chord;
                            std::array<char, 256> text{};
                            const int written =
                                std::snprintf(text.data(), text.size(), "M0 0A%.17g %.17g %.*s %.*s %.17g %.17g",
                                              radius_x, radius_y, static_cast<int>(rotation.size()), rotation.data(),
                                              static_cast<int>(flag.size()), flag.data(), end_x, end_y);
                            CHECK(written > 0 && static_cast<usize>(written) < text.size());
                            if (written <= 0 || static_cast<usize>(written) >= text.size()) continue;
                            const ReadPath path = read_text(std::string_view(text.data(), static_cast<usize>(written)));
                            CHECK(path.result.succeeded());
                            CHECK(same_counts(path.measured, path.result));
                            CHECK(all_finite(path.points));
                            const usize arc_verbs = path.verbs.size() - 1U;
                            const bool one_line = arc_verbs == 1U && path.verbs[1] == Verb::line;
                            bool cubics = arc_verbs >= 1U && arc_verbs <= 4U;
                            for (usize index = 1U; index < path.verbs.size(); ++index) {
                                cubics = cubics && path.verbs[index] == Verb::cubic;
                            }
                            CHECK(one_line || cubics);
                            CHECK(!path.points.empty() && path.points.back().x == end_x &&
                                  path.points.back().y == end_y);
                            if (one_line) line_arcs = line_arcs + 1U;
                            if (cubics) cubic_arcs = cubic_arcs + 1U;
                        }
                    }
                }
            }
        }
    }
    // The negative control: both outcomes are reached.
    CHECK(cubic_arcs != 0U);
    CHECK(line_arcs != 0U);
}

void test_close_starts_a_subpath() {
    // A line after Z starts at the closed subpath's start with a move.
    const ReadPath path = read_text("M 1 1 L 5 1 L 5 5 Z L 1 9");
    const std::vector<Verb> verbs{Verb::move, Verb::line, Verb::line, Verb::close, Verb::move, Verb::line};
    CHECK(path.result.succeeded() && path.verbs == verbs);
    CHECK(path.points.size() == 5U);
    if (path.points.size() == 5U) {
        CHECK(path.points[3] == (Point{1.0, 1.0}));
        CHECK(path.points[4] == (Point{1.0, 9.0}));
    }
    // A relative command after Z is relative to that start.
    const ReadPath relative = read_text("M 2 2 l 4 0 z l 0 4");
    CHECK(relative.result.succeeded() && relative.points.size() == 4U);
    if (relative.points.size() == 4U) CHECK(relative.points[3] == (Point{2.0, 6.0}));
}

void test_errors() {
    // Refused by the theme language before the move, kept here.
    const ReadPath bad_flag = read_text("M 0 0 A 1 1 0 2 1 2 2");
    CHECK(bad_flag.result.problem == Problem::syntax);
    CHECK(bad_flag.result.verb_count == 1U && bad_flag.result.point_count == 1U);
    CHECK(same_counts(bad_flag.measured, bad_flag.result));
    const ReadPath no_move = read_text("L 0 0");
    CHECK(no_move.result.problem == Problem::syntax && no_move.result.verb_count == 0U);
    CHECK(no_move.result.error_offset == 0U);
    // The offset is the first command's, wherever it stands.
    const ReadPath late_line = read_text("  l 1 1");
    CHECK(late_line.result.problem == Problem::syntax && late_line.result.error_offset == 2U);
    CHECK(same_counts(late_line.measured, late_line.result));
    const ReadPath truncated = read_text("M 0 0 L");
    CHECK(truncated.result.problem == Problem::syntax && truncated.result.verb_count == 1U);
    CHECK(truncated.result.error_offset == 7U);
    const ReadPath after_close = read_text("M 0 0 L 1 1 Z 3 3");
    CHECK(after_close.result.problem == Problem::syntax && after_close.result.verb_count == 3U);
    const ReadPath empty = read_text("");
    CHECK(empty.result.problem == Problem::syntax && empty.result.error_offset == 0U);
    const ReadPath blank = read_text("  ,  ");
    CHECK(blank.result.problem == Problem::syntax);
    const ReadPath stray = read_text("M 0 0 L 1 # 2");
    CHECK(stray.result.problem == Problem::syntax && stray.result.verb_count == 1U);
    const ReadPath exponent = read_text("M 1e 2");
    CHECK(exponent.result.problem == Problem::syntax);
    const ReadPath overflow = read_text("M 1e400 0");
    CHECK(overflow.result.problem == Problem::syntax);
    // The first error stops the read with the whole commands before it: the
    // arc's pieces are written together or not at all.
    const ReadPath partial = read_text("M 0 0 L 10 0 A 5 5 0 0 1 20 0 L x");
    CHECK(partial.result.problem == Problem::syntax);
    CHECK(partial.result.verb_count == 4U && partial.result.point_count == 8U);
}

void test_storage() {
    const std::string_view text = "M 0 0 L 10 0 A 10 10 0 0 1 30 0 Z";
    const Result measured = stxlib::path_data::measure(bytes_of(text));
    CHECK(measured.succeeded() && measured.verb_count == 5U && measured.point_count == 8U);
    // Room for three verbs: the arc's two pieces do not fit after the move
    // and the line, which are written.
    std::array<Verb, 3> verbs{};
    std::array<Point, 8> points{};
    const MutableView<Verb> verb_view(verbs.data(), verbs.size());
    const MutableView<Point> point_view(points.data(), points.size());
    const Result short_verbs = stxlib::path_data::read(bytes_of(text), verb_view, point_view);
    CHECK(short_verbs.problem == Problem::storage_exceeded);
    CHECK(short_verbs.verb_count == 2U && short_verbs.point_count == 2U);
    // The offset is the command that did not fit (the arc's letter), not
    // the end of its arguments.
    CHECK(short_verbs.error_offset == 13U);
    CHECK(verbs[0] == Verb::move && verbs[1] == Verb::line);
    // Exactly the measured storage reads it whole.
    std::array<Verb, 5> exact_verbs{};
    const MutableView<Verb> exact_view(exact_verbs.data(), exact_verbs.size());
    const Result exact = stxlib::path_data::read(bytes_of(text), exact_view, point_view);
    CHECK(exact.succeeded() && exact.verb_count == 5U && exact.point_count == 8U);
    CHECK(stxlib::path_data::points_of(Verb::cubic) == 3U && stxlib::path_data::points_of(Verb::close) == 0U);
}

} // namespace

int main() {
    test_commands();
    test_smooth_curves();
    test_arcs();
    test_arc_extremes();
    test_close_starts_a_subpath();
    test_errors();
    test_storage();
    return stxlib_tests::finish("stxlib_path_data_tests");
}
