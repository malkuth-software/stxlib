// std::exception_ptr holding exceptions that own heap text: libc++'s
// std::out_of_range and std::runtime_error (a reference-counted message)
// and a class with a std::string member (a deep copy). Each is captured
// with current_exception inside a catch, rethrown several times, caught
// by reference and by value, passed on with `throw;` from a
// catch (const std::exception&) (the shape of GUI.Forms'
// rethrow_delivered), captured again inside nested catches, and its
// pointers released in both orders. Every copy the runtime makes must go
// through the type's copy constructor and every object must be destroyed
// once: a bitwise copy or a second destruction frees the message twice,
// which the heap ends with __fastfail, and the live counts below differ.

#include "case_support.hpp"

#include <exception>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

int live = 0;

// Longer than any small-string buffer, so the text is on the heap.
const char* const long_text = "a message long enough to live on the heap, not in the string object";

class Note final : public std::exception {
public:
    explicit Note(const char* const note_text) : text_(note_text) {
        live = live + 1;
    }
    Note(const Note& other) : std::exception(other), text_(other.text_) {
        live = live + 1;
    }
    Note& operator=(const Note&) = delete;
    ~Note() override {
        live = live - 1;
    }
    const char* what() const noexcept override {
        return text_.c_str();
    }

private:
    std::string text_;
};

// A delivering call's channel: the exception a handler threw, kept.
template <typename Thrown>
std::exception_ptr keep(const char* const text) {
    std::exception_ptr kept{};
    try {
        throw Thrown(text);
    } catch (const std::exception&) {
        kept = std::current_exception();
    }
    return kept;
}

// rethrow_delivered: rethrow, catch as std::exception, pass it on.
[[noreturn]] __attribute__((noinline)) void pass_on(const std::exception_ptr& kept) {
    try {
        std::rethrow_exception(kept);
    } catch (const std::exception&) {
        throw;
    }
}

// The same shape with the pointer and both catches in one frame, as when
// the delivering call is inlined into its caller.
template <typename Thrown>
const char* deliver_inline(const char* const text) {
    const char* result = "none";
    try {
        std::exception_ptr kept{};
        try {
            throw Thrown(text);
        } catch (const std::exception&) {
            kept = std::current_exception();
        }
        try {
            std::rethrow_exception(kept);
        } catch (const std::exception&) {
            throw;
        }
    } catch (const Thrown&) {
        result = "caught";
    }
    return result;
}

template <typename Thrown>
void rounds(const char* const name) {
    std::exception_ptr kept = keep<Thrown>(long_text);
    for (int round = 0; round < 3; ++round) {
        try {
            pass_on(kept);
        } catch (const Thrown& caught) {
            SAYF("%s round %d by reference: %.9s live %d", name, round, caught.what(), live);
        }
    }
    try {
        std::rethrow_exception(kept);
    } catch (Thrown caught) {
        SAYF("%s by value: %.9s live %d", name, caught.what(), live);
    }
    std::exception_ptr copy = kept;
    std::exception_ptr again{};
    try {
        try {
            pass_on(copy);
        } catch (const std::exception&) {
            again = std::current_exception();
            try {
                pass_on(kept);
            } catch (const std::exception& inner) {
                SAYF("%s nested inner: %.9s", name, inner.what());
                throw;
            }
        }
    } catch (const Thrown& outer) {
        SAYF("%s nested outer: %.9s live %d", name, outer.what(), live);
    }
    kept = nullptr;
    try {
        pass_on(again);
    } catch (const std::exception& caught) {
        SAYF("%s recaptured after the first went: %.9s", name, caught.what());
    }
    again = nullptr;
    try {
        pass_on(copy);
    } catch (const std::exception& caught) {
        SAYF("%s last copy: %.9s", name, caught.what());
    }
    copy = nullptr;
    SAYF("%s inline: %s live %d", name, deliver_inline<Thrown>(long_text), live);
}

} // namespace

int main() {
    rounds<std::out_of_range>("out_of_range");
    rounds<std::runtime_error>("runtime_error");
    rounds<Note>("note");
    SAYF("live at end %d", live);
    return 0;
}
