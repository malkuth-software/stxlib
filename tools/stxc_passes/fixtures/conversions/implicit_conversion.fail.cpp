// STXC implicit-conversion, forbidden forms: a converting constructor or a
// conversion operator that is not explicit, and an implicit use of one
// declared outside the gate (host/, exempt in the test's scope file).
#include "host/foreign.hpp"

namespace fixtures {

class Meters final {
public:
    Meters(const double value) noexcept : value_(value) {} // expect: stxc-implicit-conversion

    [[nodiscard]] double value() const noexcept {
        return value_;
    }

private:
    double value_ = 0.0;
};

class Defaulted final {
public:
    Defaulted(const int first, const int second = 0) noexcept : sum_(first + second) {} // expect: stxc-implicit-conversion

    [[nodiscard]] int sum() const noexcept {
        return sum_;
    }

private:
    int sum_ = 0;
};

class Seconds final {
public:
    Seconds(long long count) noexcept; // expect: stxc-implicit-conversion

    [[nodiscard]] long long count() const noexcept {
        return count_;
    }

private:
    long long count_ = 0;
};

// The out-of-line definition repeats the declaration: one finding, above.
Seconds::Seconds(const long long count) noexcept : count_(count) {}

template <typename Value>
class Wrapper final {
public:
    explicit Wrapper(const Value value) noexcept : value_(value) {}
    template <typename Other>
    Wrapper(const Wrapper<Other>& other) noexcept : value_(other.raw()) {} // expect: stxc-implicit-conversion

    [[nodiscard]] Value raw() const noexcept {
        return value_;
    }

private:
    Value value_{};
};

class Counted final {
public:
    template <typename... Arguments>
    Counted(const Arguments&... arguments) noexcept : count_(sizeof...(arguments)) {} // expect: stxc-implicit-conversion

    [[nodiscard]] unsigned long count() const noexcept {
        return count_;
    }

private:
    unsigned long count_ = 0U;
};

class Stated final {
public:
    explicit(false) Stated(const int value) noexcept : value_(value) {} // expect: stxc-implicit-conversion

    [[nodiscard]] int value() const noexcept {
        return value_;
    }

private:
    int value_ = 0;
};

class Flag final {
public:
    operator bool() const noexcept { // expect: stxc-implicit-conversion-operator
        return set_;
    }

private:
    bool set_ = false;
};

int take_foreign(const Foreign foreign) {
    const int value = foreign.value();
    return value;
}

int use_foreign() {
    const int value = take_foreign(3); // expect: stxc-implicit-conversion-use
    return value;
}

} // namespace fixtures
