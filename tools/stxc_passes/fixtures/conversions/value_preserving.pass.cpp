// The regression fixture: the value-preserving conversions the four bans
// leave allowed (integrity upgrade, section 3). No rule reports any of them.
namespace fixtures {

enum Colour { red, green, blue };

struct Shape {
    int sides = 0;
};

struct Circle final : Shape {};

double widened_integer(const int value) {
    const double result = value;
    return result;
}

double widened_float(const float value) {
    const double result = value;
    return result;
}

int enumerator_value(const Colour colour) {
    const int result = colour;
    return result;
}

const void* erased_pointer(const int* const pointer) {
    const void* const result = pointer;
    return result;
}

bool mixed_comparison(const int left, const double right) {
    const bool result = left < right;
    return result;
}

long long widened_signed(const int value) {
    const long long result = value;
    return result;
}

unsigned int promoted_unsigned(const unsigned short value) {
    const unsigned int result = value;
    return result;
}

int promoted_sum(const unsigned short left, const unsigned short right) {
    const int result = left + right;
    return result;
}

const Shape& non_virtual_base(const Circle& circle) {
    const Shape& shape = circle;
    return shape;
}

double product_of_doubles(const float scale, const double value) {
    const double result = scale * value;
    return result;
}

} // namespace fixtures
