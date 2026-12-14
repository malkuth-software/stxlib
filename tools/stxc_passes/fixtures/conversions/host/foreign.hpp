#pragma once

// An exempt zone's type (the test's scope file exempts host/): its
// converting constructor is outside the gate, so the gate reports its uses.
namespace fixtures {

class Foreign final {
public:
    Foreign(const int value) noexcept : value_(value) {}

    [[nodiscard]] int value() const noexcept {
        return value_;
    }

private:
    int value_ = 0;
};

} // namespace fixtures
