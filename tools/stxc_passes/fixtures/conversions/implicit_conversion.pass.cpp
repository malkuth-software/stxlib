// STXC implicit-conversion, allowed forms: explicit constructors and
// operators, copy and move, deleted conversions, a conditional explicit
// (a stated choice), and constructors that need two arguments.
namespace fixtures {

class Meters final {
public:
    explicit Meters(const double value) noexcept : value_(value) {}
    Meters(const Meters& other) noexcept : value_(other.value_) {}
    Meters(Meters&& other) noexcept : value_(other.value_) {}
    Meters& operator=(const Meters& other) noexcept {
        value_ = other.value_;
        return *this;
    }
    Meters& operator=(Meters&& other) noexcept {
        value_ = other.value_;
        return *this;
    }
    ~Meters() noexcept {}

    [[nodiscard]] double value() const noexcept {
        return value_;
    }

private:
    double value_ = 0.0;
};

class Refused final {
public:
    explicit Refused(const double value) noexcept : value_(value) {}
    Refused(int value) = delete;

    [[nodiscard]] double value() const noexcept {
        return value_;
    }

private:
    double value_ = 0.0;
};

class Conditional final {
public:
    template <typename Value>
    explicit(sizeof(Value) > 4U) Conditional(const Value value) noexcept : wide_(sizeof(value) > 4U) {}

    [[nodiscard]] bool wide() const noexcept {
        return wide_;
    }

private:
    bool wide_ = false;
};

class Pair final {
public:
    Pair(const int first, const int second) noexcept : sum_(first + second) {}

    [[nodiscard]] int sum() const noexcept {
        return sum_;
    }

private:
    int sum_ = 0;
};

class Flag final {
public:
    explicit operator bool() const noexcept {
        return set_;
    }

private:
    bool set_ = false;
};

double meters_value(const double value) {
    const Meters meters(value);
    const double result = meters.value();
    return result;
}

} // namespace fixtures
