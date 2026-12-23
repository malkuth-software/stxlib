#pragma once

// The precompiled header of the exception_pointer_header case: every throw
// of HeaderNote is in this header, in non-template inline functions, so
// only the header's own compilation analyses it. Clang on the Microsoft
// ABI records the copy constructor a catchable type names while it
// analyses a throw, and does not keep that record in a precompiled header
// or module (llvm/llvm-project issue 53486, open as PR 114075): a source
// that reads this header from its precompiled form can then emit the
// catchable type with no copy constructor, and every runtime copies such
// an object bit for bit.

#include <exception>
#include <string>

inline int header_live = 0;

class HeaderNote final : public std::exception {
public:
    explicit HeaderNote(const char* const note_text) : text_(note_text) {
        header_live = header_live + 1;
    }
    HeaderNote(const HeaderNote& other) : std::exception(other), text_(other.text_) {
        header_live = header_live + 1;
    }
    HeaderNote& operator=(const HeaderNote&) = delete;
    ~HeaderNote() override {
        header_live = header_live - 1;
    }
    const char* what() const noexcept override {
        return text_.c_str();
    }

private:
    std::string text_;
};

[[noreturn]] inline void throw_header_note() {
    throw HeaderNote("a message long enough to live on the heap, not in the string object");
}

inline std::exception_ptr keep_header_note() {
    std::exception_ptr kept{};
    try {
        throw_header_note();
    } catch (const std::exception&) {
        kept = std::current_exception();
    }
    return kept;
}
