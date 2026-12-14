// STXC dangerous-conversion, forbidden forms: a view made implicitly from a
// temporary that outlives the statement (where -Wdangling does not see
// it), a std::unique_ptr upcast to a base without a virtual destructor,
// and text made from a character pointer that may be null.
#include <array>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace fixtures {

// A view from a temporary: Text is a first-party owner that clang does not
// mark gsl::Owner, and its conversion is not lifetimebound, so -Wdangling
// does not see the view dangle.
class Text final {
public:
    explicit Text(const std::string_view text) : text_(text) {}

    operator std::string_view() const noexcept {
        return text_;
    }

private:
    std::string text_;
};

Text make_text() {
    return Text(std::string_view("made"));
}

std::size_t kept_view() {
    const std::string_view view = make_text(); // expect: stxc-dangerous-conversion-view-temporary
    return view.size();
}

struct Buffer final {
    int first = 0;
};

class [[gsl::Pointer]] Window final {
public:
    Window(const Buffer& buffer) noexcept : start_(&buffer.first) {}

    [[nodiscard]] int first() const noexcept {
        return *start_;
    }

private:
    const int* start_ = nullptr;
};

Window returned_window() {
    return Buffer{}; // expect: stxc-dangerous-conversion-view-temporary
}

int assigned_window(const Buffer& kept) {
    Window window = kept;
    window = Buffer{}; // expect: stxc-dangerous-conversion-view-temporary
    return window.first();
}

struct Framed final {
    Window window = Buffer{}; // expect: stxc-dangerous-conversion-view-temporary
};

int aggregate_window() {
    const Framed framed{Buffer{}}; // expect: stxc-dangerous-conversion-view-temporary
    return framed.window.first();
}

// An owner upcast that deletes through a base without a virtual destructor.
struct Plain {
    int value = 0;
};

struct PlainChild final : Plain {
    int more = 0;
};

std::unique_ptr<Plain> returned_owner() {
    std::unique_ptr<PlainChild> child = std::make_unique<PlainChild>();
    return child; // expect: stxc-dangerous-conversion-owner-upcast
}

int made_owner() {
    const std::unique_ptr<Plain> owner(new PlainChild()); // expect: stxc-dangerous-conversion-owner-upcast
    return (*owner).value;
}

int assigned_owner() {
    std::unique_ptr<Plain> owner = std::make_unique<Plain>();
    owner = std::make_unique<PlainChild>(); // expect: stxc-dangerous-conversion-owner-upcast
    owner.reset(new PlainChild()); // expect: stxc-dangerous-conversion-owner-upcast
    return (*owner).value;
}

// Text from a pointer that may be null.
std::size_t copied_pointer(const char* const text) {
    const std::string copy(text); // expect: stxc-dangerous-conversion-null-text
    return copy.size();
}

// A zero-length std::array's data() may be null.
std::size_t empty_buffer() {
    const std::array<char, 0> buffer{};
    const std::string copy(buffer.data()); // expect: stxc-dangerous-conversion-null-text
    return copy.size();
}

std::size_t viewed_pointer(const char* const text) {
    const std::string_view view = text; // expect: stxc-dangerous-conversion-null-text
    return view.size();
}

void assigned_pointer(std::string& target, const char* const text) {
    target = text; // expect: stxc-dangerous-conversion-null-text
    target += text; // expect: stxc-dangerous-conversion-null-text
    target.append(text); // expect: stxc-dangerous-conversion-null-text
}

} // namespace fixtures
