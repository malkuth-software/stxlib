// exception_ptr with a class thrown only from a precompiled header
// (exception_pointer_header.hpp, which says why). Checked against
// exception_pointer_header.expected rather than the oracle: a catchable
// type emitted without its copy constructor is copied bit for bit by
// vcruntime as well, so both sides would agree on the wrong counts.

#include "case_support.hpp"
#include "exception_pointer_header.hpp"

#include <exception>

int main() {
    std::exception_ptr kept = keep_header_note();
    SAYF("kept live %d", header_live);
    for (int round = 0; round < 3; ++round) {
        try {
            try {
                std::rethrow_exception(kept);
            } catch (const std::exception&) {
                throw;
            }
        } catch (const HeaderNote& caught) {
            SAYF("round %d: %.9s live %d", round, caught.what(), header_live);
        }
    }
    try {
        std::rethrow_exception(kept);
    } catch (HeaderNote caught) {
        SAYF("by value: %.9s live %d", caught.what(), header_live);
    }
    std::exception_ptr copy = kept;
    kept = nullptr;
    SAYF("one copy left live %d", header_live);
    copy = nullptr;
    SAYF("live at end %d", header_live);
    return 0;
}
