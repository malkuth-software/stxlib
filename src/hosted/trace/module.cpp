// This module's trace word. Linked into every module that holds traced
// functions: the word is private to the module, so testing it needs no
// indirection, and a module loaded while tracing is on starts with it set.

#include "hosted/trace/modules.hpp"

extern "C" {
#if !defined(_WIN32)
__attribute__((visibility("hidden")))
#endif
stxlib::u32 stx_trace_word = 0;
}

namespace stxlib::trace {

namespace {

// Joined at load and left at unload, each under the loader's order.
class ModuleWord final {
public:
    ModuleWord() noexcept : entry_{&stx_trace_word, nullptr} { join_modules(entry_); }
    ~ModuleWord() { leave_modules(entry_); }
    ModuleWord(const ModuleWord&) = delete;
    ModuleWord& operator=(const ModuleWord&) = delete;

private:
    ModuleEntry entry_;
};

const ModuleWord module_word{};

} // namespace

} // namespace stxlib::trace
