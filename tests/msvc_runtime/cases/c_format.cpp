// The C library's formatting and parsing, as round trips that hold under
// any conforming library: every finite double printed with %.17g and %a
// reads back to the same bits through strtod and sscanf; every integer at
// the edges of its type prints and reads back through strtoll, strtoull and
// sscanf in each base printf offers; the fixed conversions print the
// standard's text. The class: a formatter and its parser disagreeing about
// a value (rounding, digits, signs, bases, widths).

#include "case_support.hpp"

#include <errno.h>
#include <float.h>
#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

namespace {

struct Count {
    int checked;
    int wrong;
};

uint64_t bits_of(const double value) {
    uint64_t bits = 0;
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

double double_of(const uint64_t bits) {
    double value = 0.0;
    memcpy(&value, &bits, sizeof value);
    return value;
}

// xorshift64: the same sequence under either library.
uint64_t next(uint64_t& state) {
    state = state ^ (state << 13);
    state = state ^ (state >> 7);
    state = state ^ (state << 17);
    return state;
}

void check_double(Count& count, const double value) {
    char text[64];
    const char* const formats[2] = {"%.17g", "%a"};
    for (int index = 0; index < 2; ++index) {
        snprintf(text, sizeof text, formats[index], value);
        char* end = nullptr;
        const double parsed = strtod(text, &end);
        double scanned = 0.0;
        const int fields = sscanf(text, "%lf", &scanned);
        count.checked = count.checked + 1;
        if (bits_of(parsed) != bits_of(value) || *end != '\0' || fields != 1 || bits_of(scanned) != bits_of(value)) {
            count.wrong = count.wrong + 1;
            if (count.wrong <= 5) SAYF("double %016llx: %s reads back as %016llx", static_cast<unsigned long long>(bits_of(value)), text,
                                       static_cast<unsigned long long>(bits_of(parsed)));
        }
    }
}

void check_signed(Count& count, const long long value) {
    char text[80];
    snprintf(text, sizeof text, "%lld %+lld %20lld %-20lld|", value, value, value, value);
    long long first = 0;
    long long second = 0;
    long long third = 0;
    long long fourth = 0;
    const int fields = sscanf(text, "%lld %lld %lld %lld|", &first, &second, &third, &fourth);
    char* end = nullptr;
    errno = 0;
    const long long parsed = strtoll(text, &end, 10);
    count.checked = count.checked + 1;
    if (fields != 4 || first != value || second != value || third != value || fourth != value || parsed != value || errno != 0) {
        count.wrong = count.wrong + 1;
        if (count.wrong <= 5) SAYF("signed %lld: %s", value, text);
    }
}

void check_unsigned(Count& count, const unsigned long long value) {
    char text[160];
    snprintf(text, sizeof text, "%llu %llo %llx %llX %#llx %#llo", value, value, value, value, value, value);
    unsigned long long decimal = 0;
    unsigned long long octal = 0;
    unsigned long long lower = 0;
    unsigned long long upper = 0;
    unsigned long long prefixed = 0;
    unsigned long long prefixed_octal = 0;
    const int fields = sscanf(text, "%llu %llo %llx %llX %llx %llo", &decimal, &octal, &lower, &upper, &prefixed, &prefixed_octal);
    char* end = nullptr;
    errno = 0;
    const unsigned long long parsed = strtoull(text, &end, 0);
    count.checked = count.checked + 1;
    if (fields != 6 || decimal != value || octal != value || lower != value || upper != value || prefixed != value
        || prefixed_octal != value || parsed != value || errno != 0) {
        count.wrong = count.wrong + 1;
        if (count.wrong <= 5) SAYF("unsigned %llu: %s", value, text);
    }
}

} // namespace

int main() {
    Count doubles{0, 0};
    const double edges[] = {0.0, -0.0, DBL_MIN, -DBL_MIN, DBL_MAX, -DBL_MAX, DBL_TRUE_MIN, -DBL_TRUE_MIN, 1.0, 0.1, 1e23,
                            5e-324, 2.2250738585072009e-308, 9007199254740993.0, 123456789012345678.0, 0.3};
    for (const double edge : edges) check_double(doubles, edge);
    uint64_t state = 0x9E3779B97F4A7C15ULL;
    for (int round = 0; round < 200000; ++round) {
        const double value = double_of(next(state));
        if (isfinite(value)) check_double(doubles, value);
    }
    SAYF("doubles: %d round trips, %d wrong", doubles.checked, doubles.wrong);

    Count integers{0, 0};
    const long long signed_edges[] = {0, 1, -1, 9, -10, INT32_MAX, INT32_MIN, INT64_MAX, INT64_MIN, INT64_MIN + 1};
    for (const long long edge : signed_edges) check_signed(integers, edge);
    const unsigned long long unsigned_edges[] = {0, 1, 7, 8, 15, 16, UINT32_MAX, UINT64_MAX, UINT64_MAX - 1};
    for (const unsigned long long edge : unsigned_edges) check_unsigned(integers, edge);
    for (int round = 0; round < 50000; ++round) {
        const uint64_t value = next(state) >> (next(state) % 64);
        check_signed(integers, static_cast<long long>(value));
        check_unsigned(integers, value);
    }
    SAYF("integers: %d round trips, %d wrong", integers.checked, integers.wrong);

    // Overflow and range: the result clamps and errno is ERANGE.
    errno = 0;
    const long long clamped = strtoll("-99999999999999999999", nullptr, 10);
    SAYF("strtoll overflow: %s, errno %s", clamped == INT64_MIN ? "INT64_MIN" : "other", errno == ERANGE ? "ERANGE" : "other");
    errno = 0;
    const double huge = strtod("1e999", nullptr);
    SAYF("strtod overflow: %s, errno %s", huge == HUGE_VAL ? "HUGE_VAL" : "other", errno == ERANGE ? "ERANGE" : "other");

    // Fixed text the standard defines.
    char text[256];
    snprintf(text, sizeof text, "[%5d][%-5d][%05d][%x][%X][%o][%c][%s][%.3s][%10.4f][%-10.2e][%g][%G]", 42, 42, 42, 255, 255, 8,
             'z', "text", "abcdef", 3.14159265, 1234.5, 0.0001, 1e-10);
    say(text);
    snprintf(text, sizeof text, "[%f][%e][%g][%f][%F]", INFINITY, -INFINITY, NAN, 1.5, 2.5);
    say(text);
    // snprintf reports the length it would have written.
    const int wanted = snprintf(text, 4, "%s", "abcdefgh");
    SAYF("snprintf into 4: %d, \"%s\"", wanted, text);
    return doubles.wrong == 0 && integers.wrong == 0 ? 0 : 1;
}
